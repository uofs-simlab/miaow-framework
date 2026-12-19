#include "distributed.hpp"
#include "internal.hpp"

#include <chrono>
#include <exception>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

#include <caf/actor_from_state.hpp>
#include <caf/after.hpp>
#include <caf/io/middleman.hpp>
#include <caf/scoped_actor.hpp>

namespace miaow::core {

namespace {

constexpr std::chrono::seconds registration_timeout{60};

struct ProcessManager {
    caf::event_based_actor* self_;
    const PmixSession* session_;
    std::shared_ptr<const TaskExecutorRegistry> registry_;
    RuntimeOptions options_;
    caf::actor subprocess_registration_actor_;
    std::uint16_t subprocess_registration_port_;

    caf::behavior make_behavior() {
        return {
            // Install the coordinator monitor before confirming the reverse connection
            [this](caf::get_atom, caf::actor coordinator_actor) {
                self_->monitor(coordinator_actor, [this](const caf::error& reason) {
                    if (reason) {
                        PmixSession::abort("Lost connection to rank 0: " +
                                           caf::to_string(reason));
                    }
                    caf::anon_send_exit(subprocess_registration_actor_,
                                        caf::exit_reason::user_shutdown);
                    self_->quit(reason);
                });
                return session_->rank_;
            },
            // During orderly shutdown, the coordinator manager always exits first
            [this](caf::monitor_atom, ProcessRank rank, caf::actor manager_actor) {
                self_->monitor(manager_actor, [rank](const caf::error& reason) {
                    PmixSession::abort("Lost connection to rank " + std::to_string(rank) +
                                       ": " + caf::to_string(reason));
                });
            },
            // CAF shares pending and established connections to a published actor.
            [this](caf::connect_atom, std::string host,
                   std::uint16_t port) -> caf::result<caf::pong_atom> {
                if (session_->listen_address_) {
                    host = session_->listen_address_;
                }
                auto reply = self_->make_response_promise<caf::pong_atom>();
                self_->mail(caf::connect_atom_v, std::move(host), port)
                    .request(self_->system().middleman().actor_handle(),
                             registration_timeout)
                    .then(
                        [reply](const caf::node_id&, const caf::strong_actor_ptr& peer,
                                const std::set<std::string>&) mutable {
                            // The peer must have processed our handshake before it
                            // can send a direct request in the opposite direction.
                            reply.delegate(caf::actor_cast<caf::actor>(peer),
                                           caf::ping_atom_v);
                        },
                        [reply](const caf::error& error) mutable { reply.deliver(error); });
                return reply;
            },
            [](caf::ping_atom) { return caf::pong_atom_v; },
            // Each rank constructs the executor from its own registry.
            [this](caf::spawn_atom, TaskExecutorId executor_id,
                   std::string log_directory) -> caf::result<ProcessRank, caf::actor> {
                caf::actor job_actor = caf::actor_cast<caf::actor>(self_->current_sender());
                caf::actor unit_actor =
                    self_->spawn(caf::actor_from_state<SimulationUnit>, executor_id,
                                 registry_, subprocess_registration_actor_,
                                 subprocess_registration_port_,
                                 options_.task_request_timeout_,
                                 options_.subprocess_shutdown_grace_period_,
                                 std::move(log_directory), std::move(job_actor));
                return {session_->rank_, std::move(unit_actor)};
            },
            [this](caf::close_atom) { self_->quit(); }};
    }
};

} // namespace

void DistributedRuntime::connect(
    caf::actor_system& system, const std::shared_ptr<const TaskExecutorRegistry>& registry,
    const RuntimeOptions& options, const caf::actor& subprocess_registration_actor,
    std::uint16_t subprocess_registration_port) try {
    // Rank zero listens only during registration.
    caf::scoped_actor self{system};
    std::uint16_t port = 0;
    if (session_.rank_ == 0) {
        const auto published = system.middleman().publish(caf::actor_cast<caf::actor>(self),
                                                          0, session_.listen_address_);
        if (!published) {
            throw std::runtime_error("Failed to publish coordinator: " +
                                     caf::to_string(published.error()));
        }
        port = *published;
    }
    const auto [host, coordinator_port] = session_.exchange_endpoint(port);

    // Managers must outlive the jobs counted by await_all_actors_done()
    process_manager_actor_ =
        system.spawn<caf::hidden>(caf::actor_from_state<ProcessManager>, &session_,
                                  registry, options, subprocess_registration_actor,
                                  subprocess_registration_port);
    if (session_.rank_ != 0) {
        const auto registration = system.middleman().remote_actor(host, coordinator_port);
        if (!registration) {
            throw std::runtime_error("Failed to connect to coordinator: " +
                                     caf::to_string(registration.error()));
        }
        // Rank zero already has a connection to each peer. Rank one only initiates.
        if (session_.rank_ > 1) {
            const auto published = system.middleman().publish(process_manager_actor_, 0,
                                                              session_.listen_address_);
            if (!published) {
                throw std::runtime_error("Failed to publish process manager: " +
                                         caf::to_string(published.error()));
            }
            port = *published;
        }
        const auto result = self->mail(session_.hostname_, port, process_manager_actor_)
                                .request(*registration, registration_timeout)
                                .receive();
        if (!result) {
            throw std::runtime_error("Process registration failed: " +
                                     caf::to_string(result.error()));
        }
        return;
    }

    process_manager_actors_.resize(session_.process_count_);
    process_manager_actors_[0] = process_manager_actor_;
    endpoints_.resize(session_.process_count_);
    endpoints_[0].first = session_.hostname_;
    const auto deadline = std::chrono::steady_clock::now() + registration_timeout;
    for (std::size_t i = 1; i < session_.process_count_; ++i) {
        self->receive(
            [&](std::string hostname, std::uint16_t peer_port, caf::actor manager_actor) {
                const auto rank =
                    self->mail(caf::get_atom_v, process_manager_actor_)
                        .request(manager_actor, deadline - std::chrono::steady_clock::now())
                        .receive<ProcessRank>();
                if (!rank) {
                    throw std::runtime_error("Process manager did not reply: " +
                                             caf::to_string(rank.error()));
                }
                process_manager_actors_.at(*rank) = manager_actor;
                endpoints_[*rank] = {std::move(hostname), peer_port};
                self->mail(caf::monitor_atom_v, *rank, manager_actor)
                    .send(process_manager_actor_);
            },
            caf::after(deadline - std::chrono::steady_clock::now()) >>
                [] {
                    throw std::runtime_error("Timed out waiting for process registration");
                });
    }

    system.middleman().unpublish(self, port);

    std::set<std::string> nodes;
    for (const auto& endpoint : endpoints_) {
        nodes.insert(endpoint.first);
    }
    std::ostringstream output;
    output << "MIAOW: " << endpoints_.size() << " processes connected across "
           << nodes.size() << (nodes.size() == 1 ? " node.\n\n" : " nodes.\n\n")
           << std::left << std::setw(19) << "Rank"
           << "Hostname\n"
           << std::setw(19) << "0 (coordinator)" << endpoints_[0].first << '\n';
    for (std::size_t rank = 1; rank < endpoints_.size(); ++rank) {
        output << std::setw(19) << rank << endpoints_[rank].first << '\n';
    }
    std::cout << output.str() << std::flush;
} catch (...) {
    caf::anon_send_exit(subprocess_registration_actor, caf::exit_reason::user_shutdown);
    if (process_manager_actor_) {
        caf::scoped_actor self{system};
        caf::anon_send_exit(process_manager_actor_, caf::exit_reason::user_shutdown);
        self->wait_for(process_manager_actor_);
    }
    throw;
}

int DistributedRuntime::wait_for_shutdown(caf::actor_system& system) {
    caf::scoped_actor self{system};
    self->monitor(process_manager_actor_);
    int status = 0;
    self->receive([&](const caf::down_msg& message) { status = message.reason ? 1 : 0; });
    return status;
}

void DistributedRuntime::shutdown(caf::actor_system& system) {
    if (session_.rank_ == 0) {
        // Let jobs finish unit cleanup before ending the coordinator manager's lifetime
        system.await_all_actors_done();
        caf::scoped_actor self{system};
        self->mail(caf::close_atom_v).send(process_manager_actor_);
        self->wait_for(process_manager_actors_);
        process_manager_actors_.clear();
    } else {
        caf::scoped_actor self{system};
        self->wait_for(process_manager_actor_);
    }
    process_manager_actor_ = caf::actor{};
}

} // namespace miaow::core
