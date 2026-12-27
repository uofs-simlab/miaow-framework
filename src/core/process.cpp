#include "pmix.hpp"
#include "internal.hpp"

#include <atomic>
#include <cstdio>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <caf/actor_system.hpp>
#include <caf/config_option_set.hpp>
#include <caf/io/middleman.hpp>
#include <caf/ipv4_address.hpp>
#include <caf/ipv4_endpoint.hpp>
#include <caf/ipv4_subnet.hpp>
#include <caf/ipv6_address.hpp>
#include <caf/ipv6_endpoint.hpp>
#include <caf/ipv6_subnet.hpp>
#include <caf/scoped_actor.hpp>
#include <caf/type_id.hpp>

namespace miaow::core {

namespace {

// Prefix for temporary subprocess control directories
constexpr const char* subprocess_temp_dir_prefix = "miaow_subprocess";

// Process-wide counter for temporary control directories
std::atomic<unsigned long long> next_control_dir_id{0};

// Write setup failures to the stderr file of this worker
void write_subprocess_error(const std::string& message) {
    std::cerr << subprocess_error_prefix << ": subprocess setup error: " << message << "\n";
}

// Create diagnostics separately from application-owned model output
std::filesystem::path make_control_dir(const std::filesystem::path& log_directory) {
    if (!log_directory.empty()) {
        std::filesystem::create_directories(log_directory);
        return log_directory;
    }

    // Generate a unique temporary control directory when no output directory exists
    const unsigned long long id =
        next_control_dir_id.fetch_add(1, std::memory_order_relaxed);
    const std::chrono::nanoseconds::rep stamp =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    const std::filesystem::path control_dir =
        std::filesystem::temp_directory_path() /
        (std::string(subprocess_temp_dir_prefix) + "_" + std::to_string(stamp) + "_" +
         std::to_string(id));
    std::filesystem::create_directories(control_dir);
    return control_dir;
}

// Include a bounded stderr prefix in parent-side failure messages
std::string read_file_prefix(const std::filesystem::path& path, std::size_t max_chars) {
    std::ifstream input(path);
    if (!input.is_open()) {
        return "";
    }

    std::string text(max_chars, '\0');
    input.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(input.gcount()));
    return text;
}

// Create the diagnostic files used by one child process
SubprocessPaths make_subprocess_paths(const std::filesystem::path& log_directory,
                                      SimulationUnitId unit_id) {
    const std::filesystem::path control_dir = make_control_dir(log_directory);

    // One log pair covers all tasks executed by this unit's child
    const std::string control_stem = "unit_" + std::to_string(unit_id);

    SubprocessPaths paths;
    paths.stdout_path_ = control_dir / (control_stem + "_stdout.log");
    paths.stderr_path_ = control_dir / (control_stem + "_stderr.log");
    paths.temporary_control_dir_ = log_directory.empty();
    return paths;
}

// Remove parent-subprocess control files after successful unit shutdown
void remove_subprocess_files(const SubprocessPaths& paths) {
    std::error_code ignored_error;
    std::filesystem::remove(paths.stdout_path_, ignored_error);
    std::filesystem::remove(paths.stderr_path_, ignored_error);
    if (paths.temporary_control_dir_) {
        std::filesystem::remove(paths.stdout_path_.parent_path(), ignored_error);
    }
}

// Format a subprocess failure with termination details and retained diagnostics
std::string format_subprocess_failure(const std::string& message,
                                      const SubprocessPaths& paths,
                                      std::optional<int> status,
                                      bool termination_requested = false) {
    std::string failure_message = message;
    if (termination_requested) {
        failure_message += "; subprocess termination requested";
    } else if (status) {
        failure_message += "; subprocess exited with code " + std::to_string(*status);
    }

    const std::string stderr_text = read_file_prefix(paths.stderr_path_, 2000);
    if (!stderr_text.empty()) {
        failure_message += ": " + stderr_text;
    }
    failure_message += "; subprocess stdout log: " + paths.stdout_path_.string();
    failure_message += "; subprocess stderr log: " + paths.stderr_path_.string();
    return failure_message;
}

} // namespace

ProcessManager::Placement::~Placement() {
    if (!log_directory_.empty()) {
        std::error_code ignored;
        std::filesystem::remove(log_directory_, ignored);
    }
}

ProcessManager::Child::~Child() {
    timer_.dispose();
    job_monitor_.dispose();
}

caf::actor ProcessManager::local_actor(std::uint64_t id) const {
    if (id == 0) {
        return caf::actor_cast<caf::actor>(self_);
    }
    // A child can exit while the ranks are connecting.
    auto entry = children_.find(id);
    return entry == children_.end() ? caf::actor{} : entry->second.simulation_unit_actor_;
}

// Connect only communicating pairs. The lower rank always initiates so the
// peers cannot race to establish competing CAF routes.
void ProcessManager::prepare_inputs(JobId job, SimulationUnitId receiver,
                                    std::vector<SimulationUnitId> sources,
                                    caf::typed_response_promise<caf::pong_atom> reply) {
    auto entry = placements_.find(job);
    if (entry == placements_.end()) {
        reply.deliver(caf::make_error(caf::sec::request_receiver_down));
        return;
    }
    Placement& placement = entry->second;
    while (!sources.empty()) {
        const auto [lower, higher] =
            std::minmax(placement.units_.at(receiver), placement.units_.at(sources.back()));
        sources.pop_back();
        const auto [rank, local_launch_id] = lower;
        const auto [peer, remote_launch_id] = higher;
        const std::tuple key{rank, peer, local_launch_id, remote_launch_id};
        if (rank == peer || (rank == 0 && !local_launch_id && !remote_launch_id) ||
            placement.connected_.contains(key)) {
            continue;
        }
        const auto& [host, port] = endpoints_[peer];
        self_
            ->mail(caf::connect_atom_v, host, port, local_launch_id, remote_launch_id, peer)
            .request(managers_[rank], registration_timeout)
            .then(
                [this, job, receiver, sources = std::move(sources), key,
                 reply](caf::pong_atom) mutable {
                    if (auto current = placements_.find(job);
                        current != placements_.end()) {
                        current->second.connected_.insert(key);
                    }
                    prepare_inputs(job, receiver, std::move(sources), reply);
                },
                [reply](const caf::error& error) mutable { reply.deliver(error); });
        return;
    }
    reply.deliver(caf::pong_atom_v);
}

caf::behavior ProcessManager::make_behavior() {
    if (!process_launch_id_ && session_->rank_ == 0) {
        managers_.resize(session_->process_count_);
        managers_[0] = caf::actor_cast<caf::actor>(self_);
        endpoints_.resize(session_->process_count_);
        endpoints_[0].first = session_->hostname_;
    }

    return {
        [this](caf::put_atom, std::uint16_t port) { subprocess_port_ = port; },
#ifdef MIAOW_USE_PMIX
        [this](caf::open_atom, const caf::actor& parent, std::uint16_t port,
               TaskExecutorId executor) {
            self_->monitor(parent, [this](const caf::error& reason) {
                if (reason && !process_launch_id_) {
                    PmixSession::abort("Lost connection to rank 0: " +
                                       caf::to_string(reason));
                }
                self_->quit(reason);
            });

            if (process_launch_id_) {
                launching_manager_ = parent;
            }

            // Register as the sender. Runtime owns the startup deadline.
            auto reply = self_->make_response_promise<caf::pong_atom>();
            auto registration =
                process_launch_id_
                    ? self_->mail(register_subprocess_atom_v, process_launch_id_, executor)
                          .request(parent, caf::infinite)
                    : self_
                          ->mail(register_process_atom_v, session_->rank_,
                                 session_->hostname_, port)
                          .request(parent, caf::infinite);
            std::move(registration)
                .then([reply](caf::pong_atom) mutable { reply.deliver(caf::pong_atom_v); },
                      [reply](const caf::error& error) mutable { reply.deliver(error); });
            return reply;
        },
        [this](caf::open_atom) -> caf::result<caf::pong_atom> {
            if (registered_ == session_->process_count_) {
                return caf::pong_atom_v;
            }
            startup_ = self_->make_response_promise<caf::pong_atom>();
            return startup_;
        },
        // The coordinator keeps fixed processes addressable by rank until shutdown.
        [this](register_process_atom, ProcessRank rank, std::string host,
               std::uint16_t port) {
            caf::actor& manager = managers_.at(rank);
            manager = caf::actor_cast<caf::actor>(self_->current_sender());
            endpoints_[rank] = {std::move(host), port};
            self_->monitor(manager, [this, rank](const caf::error& reason) {
                if (!closing_) {
                    PmixSession::abort("Lost connection to rank " + std::to_string(rank) +
                                       ": " + caf::to_string(reason));
                } else if (--registered_ == 1) {
                    self_->quit();
                }
            });
            if (++registered_ == managers_.size()) {
                print_processes();
                if (startup_.pending()) {
                    startup_.deliver(caf::pong_atom_v);
                }
            }
            return caf::pong_atom_v;
        },
        // A child has its own PMIx namespace. Match it to the pending launch on this rank.
        [this](register_subprocess_atom, std::uint64_t id,
               TaskExecutorId executor) -> caf::result<caf::pong_atom> {
            const caf::actor manager = caf::actor_cast<caf::actor>(self_->current_sender());
            auto entry = children_.find(id);
            if (entry == children_.end() || entry->second.stopping_) {
                return caf::make_error(caf::sec::request_receiver_down);
            }
            // Wait for the executor factory before releasing the startup timer.
            self_
                ->mail(caf::spawn_atom_v, executor, entry->second.unit_id_, std::string{},
                       id)
                .request(manager, caf::infinite)
                .then(
                    [this, id](caf::actor unit) {
                        auto current = children_.find(id);
                        if (current == children_.end() || current->second.stopping_) {
                            return;
                        }
                        Child& child = current->second;
                        child.timer_.dispose();
                        child.simulation_unit_actor_ = unit;
                        self_->monitor(unit, [this, id](const caf::error& reason) {
                            stop(id, "subprocess simulation unit terminated: " +
                                         caf::to_string(reason));
                        });
                        child.registration_.deliver(std::move(unit));
                    },
                    [this, id](const caf::error& reason) {
                        stop(id,
                             "subprocess unit creation failed: " + caf::to_string(reason));
                    });
            return caf::pong_atom_v;
        },
        [this](caf::connect_atom, std::string host, std::uint16_t port,
               std::uint64_t local_launch_id, std::uint64_t remote_launch_id,
               ProcessRank peer_rank) -> caf::result<caf::pong_atom> {
            auto reply = self_->make_response_promise<caf::pong_atom>();
            auto introduce = [this, reply, local_launch_id,
                              remote_launch_id](caf::actor peer) mutable {
                // Each manager must deserialize the other child handle over the
                // direct connection so CAF learns the route in both directions.
                caf::actor local = local_actor(local_launch_id);
                if (!local) {
                    reply.deliver(caf::make_error(caf::sec::request_receiver_down));
                    return;
                }
                self_->mail(caf::ping_atom_v, local, remote_launch_id)
                    .request(peer, registration_timeout)
                    .then(
                        [reply](const caf::actor& remote) mutable {
                            if (remote) {
                                reply.deliver(caf::pong_atom_v);
                            } else {
                                reply.deliver(
                                    caf::make_error(caf::sec::request_receiver_down));
                            }
                        },
                        [reply](const caf::error& error) mutable { reply.deliver(error); });
            };
            if (session_->rank_ == 0) {
                introduce(managers_[peer_rank]);
                return reply;
            }
            if (session_->listen_address_) {
                host = session_->listen_address_;
            }
            self_->mail(caf::connect_atom_v, std::move(host), port)
                .request(self_->system().middleman().actor_handle(), registration_timeout)
                .then(
                    [introduce](const caf::node_id&, const caf::strong_actor_ptr& peer,
                                const std::set<std::string>&) mutable {
                        introduce(caf::actor_cast<caf::actor>(peer));
                    },
                    [reply](const caf::error& error) mutable { reply.deliver(error); });
            return reply;
        },
        [this](caf::ping_atom, const caf::actor&, std::uint64_t id) {
            return local_actor(id);
        },
#endif
        [this](create_unit_atom, JobId job, SimulationUnitId unit, TaskExecutorId executor,
               std::optional<ProcessRank> requested,
               const std::string& directory) -> caf::result<caf::message> {
            // Explicit placement leaves the round-robin position unchanged.
            const ProcessRank rank =
                requested ? *requested : next_rank_++ % managers_.size();
            if (rank >= session_->process_count_) {
                return caf::make_error(caf::sec::invalid_argument,
                                       "invalid process rank " + std::to_string(rank));
            }
            const auto job_actor = caf::actor_cast<caf::actor>(self_->current_sender());
            auto [placement, first] = placements_.try_emplace(job);
            if (first) {
                self_->monitor(job_actor,
                               [this, job](const caf::error&) { placements_.erase(job); });
            }
            // Record automatic placement before launch, including failed launches.
            if (!requested && session_->process_count_ > 1) {
                self_->mail(caf::put_atom_v, unit, rank).send(job_actor);
            }
            const auto entry = registry_->registrations_.find(executor);
            const bool isolated =
                entry != registry_->registrations_.end() &&
                std::holds_alternative<TaskExecutorRegistry::SubprocessRegistration>(
                    entry->second);
            if (isolated && placement->second.log_directory_.empty() &&
                !directory.empty()) {
                placement->second.log_directory_ = (std::filesystem::path(directory) /
                                                    "logs" / ("job_" + std::to_string(job)))
                                                       .string();
            }
            const std::uint64_t launch_id = isolated ? next_subprocess_launch_id_++ : 0;
            placement->second.units_[unit] = {rank, launch_id};
            return self_
                ->mail(caf::spawn_atom_v, executor, unit, placement->second.log_directory_,
                       launch_id)
                .delegate(managers_[rank]);
        },
        [this](prepare_inputs_atom, JobId job, SimulationUnitId receiver,
               std::vector<SimulationUnitId> sources) {
            auto reply = self_->make_response_promise<caf::pong_atom>();
            prepare_inputs(job, receiver, std::move(sources), reply);
            return reply;
        },
        [this](shutdown_atom, JobId job, SimulationUnitId unit, const caf::actor& actor,
               std::string failure, bool interrupted) {
            auto entry = placements_.find(job);
            if (entry == placements_.end() || !entry->second.units_.contains(unit)) {
                return;
            }
            const auto [rank, launch_id] = entry->second.units_.at(unit);
            if (launch_id) {
                self_->mail(shutdown_atom_v, launch_id, std::move(failure), interrupted)
                    .send(managers_[rank]);
            } else if (actor) {
                // A synchronous call can still be running. Notify the controller
                // now and keep its slot until the unit monitor reports termination.
                if (!failure.empty()) {
                    self_->mail(unit_failed_atom_v, unit, std::move(failure))
                        .send(caf::actor_cast<caf::actor>(self_->current_sender()));
                }
                caf::anon_mail(shutdown_atom_v).urgent().send(actor);
            }
        },
        [this](caf::spawn_atom, TaskExecutorId executor, SimulationUnitId unit_id,
               const std::string& directory, std::uint64_t requested_launch_id) {
            return spawn(executor, unit_id, directory,
                         caf::actor_cast<caf::actor>(self_->current_sender()),
                         requested_launch_id);
        },
        [this](spawn_result_atom, std::uint64_t id, std::string job_namespace,
               const std::string& error) {
            Child& child = children_.at(id);
            if (!error.empty()) {
                child.stopping_ = true;
                if (child.failure_.empty()) {
                    child.failure_ = "failed to launch subprocess: " + error;
                }
                finish(id, std::nullopt);
                return;
            }
            child.namespace_ = std::move(job_namespace);
            if (auto exit = early_exits_.extract(child.namespace_)) {
                finish(id, exit.mapped());
            } else if (child.termination_requested_) {
                terminate(id);
            }
        },
        [this](kill_result_atom, std::uint64_t id, const std::string& error) {
            if (auto child = children_.find(id);
                child != children_.end() && !error.empty()) {
                child->second.failure_ += "; " + error;
            }
        },
        [this](process_exit_atom, const std::string& job_namespace, int status) {
            // A short-lived child may exit before its spawn callback supplies the
            // namespace.
            bool pending = false;
            for (const auto& [id, child] : children_) {
                if (child.namespace_ == job_namespace) {
                    finish(id, status);
                    return;
                }
                pending |= child.namespace_.empty();
            }
            if (pending) {
                early_exits_[job_namespace] = status;
            }
        },
        [this](caf::get_atom, TaskResult result) -> caf::result<TaskResult> {
            if (!process_launch_id_) {
                return result;
            }
            // Only the launching process owns the stdout and stderr files.
            auto reply = self_->make_response_promise<TaskResult>();
            reply.delegate(launching_manager_, caf::get_atom_v, process_launch_id_,
                           std::move(result));
            return reply;
        },
        [this](caf::get_atom, std::uint64_t id, TaskResult result) {
            auto entry = children_.find(id);
            if (entry != children_.end()) {
                entry->second.keep_logs_ = true;
                result.record_.message_ =
                    format_subprocess_failure(result.record_.message_,
                                              *entry->second.paths_, std::nullopt);
            }
            return result;
        },
        [this](shutdown_atom, std::uint64_t id, std::string reason, bool interrupted) {
            stop(id, std::move(reason), interrupted);
        },
        [this](caf::close_atom) {
            if (managers_.size() <= 1) {
                self_->quit();
                return;
            }
            // The coordinator waits for the monitors to confirm that all peers stopped.
            closing_ = true;
            for (std::size_t rank = 1; rank < managers_.size(); ++rank) {
                self_->mail(caf::close_atom_v).send(managers_[rank]);
            }
        }};
}

// A zero requested_launch_id means the selected rank creates the unit locally.
// For isolated execution, the rank launches a subprocess. Its manager receives
// the same nonzero ID and creates the unit using its own executor registry.
caf::result<caf::actor> ProcessManager::spawn(TaskExecutorId executor_id,
                                              SimulationUnitId unit_id,
                                              const std::string& log_directory,
                                              caf::actor parent_actor,
                                              std::uint64_t requested_launch_id) {
    const auto entry = registry_->registrations_.find(executor_id);
    if (entry == registry_->registrations_.end()) {
        return caf::make_error(caf::sec::runtime_error,
                               "unknown TaskExecutorId: " + std::to_string(executor_id));
    }
    if (std::holds_alternative<TaskExecutorRegistry::TaskExecutorFactory>(entry->second)) {
        // Construct executors on the simulation unit so a factory error affects only it.
        auto factory = [registry = registry_, entry] {
            return std::get<TaskExecutorRegistry::TaskExecutorFactory>(entry->second)();
        };
        caf::actor unit =
            self_->spawn(caf::actor_from_state<SimulationUnit>, std::move(factory),
                         parent_actor, caf::actor_cast<caf::actor>(self_));

        // A subprocess hosts one simulation unit and exits when that unit stops.
        if (process_launch_id_) {
            self_->monitor(unit, [this](const caf::error& reason) { self_->quit(reason); });
            auto reply = self_->make_response_promise<caf::actor>();
            reply.delegate(unit, caf::open_atom_v);
            return reply;
        }
        self_->monitor(unit, [parent_actor, unit_id](const caf::error& reason) {
            caf::anon_mail(unit_exit_atom_v, unit_id, reason).send(parent_actor);
        });
        return unit;
    }

    // Subprocesses cannot launch further subprocesses.
    if (process_launch_id_) {
        return caf::make_error(caf::sec::invalid_argument,
                               "a child requires an in-process executor");
    }
    const auto& registration =
        std::get<TaskExecutorRegistry::SubprocessRegistration>(entry->second);

    // The child returns this ID when it registers with the launching manager.
    Child& child = children_[requested_launch_id];
    child.unit_id_ = unit_id;
    child.job_actor_ = std::move(parent_actor);
    child.job_monitor_ =
        self_->monitor(child.job_actor_, [this, requested_launch_id](const caf::error&) {
            stop(requested_launch_id);
        });
    try {
        child.paths_ = make_subprocess_paths(log_directory, unit_id);
        // Resolve the path here so a missing executable fails this unit before
        // PRRTE can propagate a launch error to the entire application.
        const auto executable = std::filesystem::canonical(registration.executable_);
        std::vector<std::string> command{executable.string(),
                                         "--parent-registration-port",
                                         std::to_string(subprocess_port_),
                                         "--launch-id",
                                         std::to_string(requested_launch_id),
                                         "--caf-scheduler-policy",
                                         registration.scheduler_policy_,
                                         "--caf-scheduler-threads",
                                         std::to_string(registration.scheduler_threads_),
                                         "--stdout",
                                         child.paths_->stdout_path_.string(),
                                         "--stderr",
                                         child.paths_->stderr_path_.string()};
        command.insert(command.end(), registration.arguments_.begin(),
                       registration.arguments_.end());
        session_->spawn(command, requested_launch_id);
        child.timer_ = self_->run_delayed(startup_timeout_, [this, requested_launch_id] {
            stop(requested_launch_id,
                 "subprocess startup timed out before the executor was ready");
        });
    } catch (const std::exception& exception) {
        std::string reason =
            child.paths_
                ? format_subprocess_failure(std::string("failed to launch subprocess: ") +
                                                exception.what(),
                                            *child.paths_, std::nullopt)
                : exception.what();
        children_.erase(requested_launch_id);
        return caf::make_error(caf::sec::request_receiver_down, std::move(reason));
    }
    child.registration_ = self_->make_response_promise<caf::actor>();
    return child.registration_;
}

void ProcessManager::stop(std::uint64_t id, std::string failure, bool interrupted) {
    auto entry = children_.find(id);
    if (entry == children_.end() || entry->second.stopping_) {
        return;
    }
    Child& child = entry->second;
    child.keep_logs_ = child.keep_logs_ || interrupted;
    child.stopping_ = true;
    child.failure_ = std::move(failure);
    child.timer_.dispose();

    if (child.simulation_unit_actor_ && shutdown_grace_period_.count() > 0) {
        caf::anon_mail(shutdown_atom_v).urgent().send(child.simulation_unit_actor_);
        child.timer_ =
            self_->run_delayed(shutdown_grace_period_, [this, id] { terminate(id); });
    } else {
        terminate(id);
    }
}

void ProcessManager::terminate(std::uint64_t id) {
    Child& child = children_.at(id);
    // The grace period may expire before PMIx supplies the child namespace.
    child.termination_requested_ = true;
    if (child.namespace_.empty()) {
        return;
    }
    try {
        session_->terminate(child.namespace_, id);
    } catch (const std::exception& error) {
        child.failure_ += std::string("; ") + error.what();
    }
}

// Only PMIx completion releases the slot. A forced stop can report status zero.
void ProcessManager::finish(std::uint64_t id, std::optional<int> status) {
    Child& child = children_.at(id);
    child.keep_logs_ = child.keep_logs_ || status != 0 || child.termination_requested_;
    if (!child.stopping_) {
        child.failure_ = child.simulation_unit_actor_
                             ? "subprocess exited unexpectedly"
                             : "subprocess exited before registration";
    }
    caf::error reason;
    if (!child.failure_.empty()) {
        reason =
            caf::make_error(caf::sec::request_receiver_down,
                            format_subprocess_failure(child.failure_, *child.paths_, status,
                                                      child.termination_requested_));
    } else if (!child.keep_logs_) {
        remove_subprocess_files(*child.paths_);
    }
    if (child.registration_.pending()) {
        child.registration_.deliver(
            reason ? reason : caf::make_error(caf::sec::request_receiver_down));
    } else {
        self_->mail(unit_exit_atom_v, child.unit_id_, reason).send(child.job_actor_);
    }
    children_.erase(id);
}

} // namespace miaow::core

namespace miaow {

bool TaskExecutorRegistry::has_subprocess_executor() const {
    for (const auto& entry : registrations_) {
        if (std::holds_alternative<SubprocessRegistration>(entry.second)) {
            return true;
        }
    }
    return false;
}

TaskExecutorId TaskExecutorRegistry::add_subprocess(std::string subprocess_executable,
                                                    std::string scheduler_policy,
                                                    std::size_t scheduler_threads) {
    return register_subprocess({std::move(subprocess_executable),
                                std::move(scheduler_policy),
                                scheduler_threads,
                                {}});
}

TaskExecutorId
TaskExecutorRegistry::register_subprocess(SubprocessRegistration registration) {
    if (registration.executable_.empty()) {
        throw std::invalid_argument("subprocess executable must be non-empty");
    }

    if (!core::is_scheduler_policy(registration.scheduler_policy_)) {
        throw std::invalid_argument(
            "subprocess scheduler policy must be sharing or stealing");
    }
    if (registration.scheduler_threads_ == 0) {
        throw std::invalid_argument("subprocess scheduler thread count must be positive");
    }

    const TaskExecutorId task_executor_id = next_task_executor_id_++;
    registrations_.emplace(task_executor_id, std::move(registration));
    return task_executor_id;
}

int run_subprocess_worker(int argc, char* argv[], const TaskExecutorRegistry& registry,
                          TaskExecutorId executor) {
    try {
        std::uint16_t port = 0;
        std::uint64_t launch_id = 0;
        std::string policy, stdout_path, stderr_path;
        std::size_t threads = 0;
        caf::config_option_set cli;
        cli.add(port, "parent-registration-port", "Parent process manager port")
            .add(launch_id, "launch-id", "Launch ID")
            .add(policy, "caf-scheduler-policy", "CAF scheduler policy")
            .add(threads, "caf-scheduler-threads", "CAF scheduler threads")
            .add(stdout_path, "stdout", "Standard output log")
            .add(stderr_path, "stderr", "Standard error log");
        caf::settings settings;
        const std::vector<std::string> args(argv + 1, argv + argc);
        const auto [error, next] = cli.parse(settings, args);
        if (error != caf::pec::success || next != args.end() || !port || !launch_id) {
            throw std::runtime_error("invalid subprocess registration arguments");
        }

        if (!std::freopen(stderr_path.c_str(), "w", stderr) ||
            !std::freopen(stdout_path.c_str(), "w", stdout)) {
            throw std::runtime_error("cannot open subprocess logs");
        }
        RuntimeOptions options;
        options.caf_scheduler_threads_ = threads;
        options.caf_scheduler_policy_ = policy;
        Runtime runtime(registry, options, port, launch_id, executor);
        return runtime.wait_for_shutdown();
    } catch (const std::exception& exception) {
        core::write_subprocess_error(exception.what());
        return 1;
    } catch (...) {
        core::write_subprocess_error("unknown exception");
        return 1;
    }
}

} // namespace miaow
