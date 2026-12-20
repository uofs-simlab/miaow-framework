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

#include <caf/after.hpp>
#include <caf/io/middleman.hpp>
#include <caf/scoped_actor.hpp>

namespace miaow::core {

void DistributedRuntime::connect(caf::actor_system& system, const caf::actor& manager) try {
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

    if (session_.rank_ != 0) {
        const auto registration = system.middleman().remote_actor(host, coordinator_port);
        if (!registration) {
            throw std::runtime_error("Failed to connect to coordinator: " +
                                     caf::to_string(registration.error()));
        }
        // Rank zero already has a connection to each peer. Rank one only initiates.
        if (session_.rank_ > 1) {
            const auto published =
                system.middleman().publish(manager, 0, session_.listen_address_);
            if (!published) {
                throw std::runtime_error("Failed to publish process manager: " +
                                         caf::to_string(published.error()));
            }
            port = *published;
        }
        const auto result = self->mail(session_.hostname_, port, manager)
                                .request(*registration, registration_timeout)
                                .receive();
        if (!result) {
            throw std::runtime_error("Process registration failed: " +
                                     caf::to_string(result.error()));
        }
        return;
    }

    process_manager_actors_.resize(session_.process_count_);
    process_manager_actors_[0] = manager;
    endpoints_.resize(session_.process_count_);
    endpoints_[0].first = session_.hostname_;
    const auto deadline = std::chrono::steady_clock::now() + registration_timeout;
    for (std::size_t i = 1; i < session_.process_count_; ++i) {
        self->receive(
            [&](std::string hostname, std::uint16_t peer_port, caf::actor manager_actor) {
                const auto rank =
                    self->mail(caf::get_atom_v, manager)
                        .request(manager_actor, deadline - std::chrono::steady_clock::now())
                        .receive<ProcessRank>();
                if (!rank) {
                    throw std::runtime_error("Process manager did not reply: " +
                                             caf::to_string(rank.error()));
                }
                process_manager_actors_.at(*rank) = manager_actor;
                endpoints_[*rank] = {std::move(hostname), peer_port};
                self->mail(caf::monitor_atom_v, *rank, manager_actor).send(manager);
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
    caf::scoped_actor self{system};
    caf::anon_send_exit(manager, caf::exit_reason::user_shutdown);
    self->wait_for(manager);
    throw;
}

} // namespace miaow::core
