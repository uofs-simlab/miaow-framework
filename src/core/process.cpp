#include "distributed.hpp"
#include "internal.hpp"

#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <caf/actor_system.hpp>
#include <caf/io/middleman.hpp>
#include <caf/ipv4_address.hpp>
#include <caf/ipv4_endpoint.hpp>
#include <caf/ipv4_subnet.hpp>
#include <caf/ipv6_address.hpp>
#include <caf/ipv6_endpoint.hpp>
#include <caf/ipv6_subnet.hpp>
#include <caf/scoped_actor.hpp>
#include <caf/type_id.hpp>

extern char** environ;

namespace miaow::core {

namespace {

// Prefix for temporary subprocess control directories
constexpr const char* subprocess_temp_dir_prefix = "miaow_subprocess";

// Allow up to 5 seconds for the subprocess to start up before timing out
constexpr std::chrono::seconds subprocess_startup_timeout{5};

// Polling interval for checking if the subprocess has exited
constexpr std::chrono::milliseconds subprocess_exit_poll_interval{10};

// Process-wide counter for temporary control directories
std::atomic<unsigned long long> next_control_dir_id{0};

// Write setup failures to the stderr file configured by posix_spawn
void write_subprocess_error(const std::string& message) {
    std::cerr << subprocess_error_prefix << ": subprocess setup error: " << message << "\n";
}

// Create diagnostics separately from application-owned model output
std::filesystem::path make_control_dir(const std::filesystem::path& log_directory) {
    if (!log_directory.empty()) {
        const std::filesystem::path directory =
            std::filesystem::absolute(log_directory).lexically_normal();
        std::filesystem::create_directories(directory);
        return directory;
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

// Attempt final child termination and reaping when actor-driven cleanup cannot continue
void try_to_terminate_and_reap_child_process(pid_t subprocess_pid) noexcept {
    // Send SIGKILL to the child when actor-driven cleanup can no longer run
    if (::kill(subprocess_pid, SIGKILL) != 0 && errno != ESRCH) {
        return;
    }

    // Retry an interrupted blocking wait until the child is reaped or waitpid fails
    int wait_status = 0;
    while (::waitpid(subprocess_pid, &wait_status, 0) < 0 && errno == EINTR) {}
}

// Parsed command-line contract used by the child to reach its parent Runtime
struct SubprocessRegistrationInfo {
    std::string host_;
    std::uint16_t port_{0};
    std::uint64_t launch_id_{0};
    std::string scheduler_policy_{"sharing"};
    std::size_t scheduler_threads_{1};
};

// Parse one unsigned command-line value without accepting suffix characters
std::uint64_t parse_unsigned_argument(const std::string& value,
                                      const std::string& argument_name,
                                      std::uint64_t maximum) {
    std::uint64_t parsed_value = 0;
    const char* begin = value.data();
    const char* end = value.data() + value.size();
    const std::from_chars_result result = std::from_chars(begin, end, parsed_value);
    if (value.empty() || result.ec != std::errc() || result.ptr != end ||
        parsed_value > maximum) {
        throw std::runtime_error("invalid " + argument_name + " value '" + value + "'");
    }
    return parsed_value;
}

// Read the registration endpoint and launch ID passed directly through argv
SubprocessRegistrationInfo parse_subprocess_registration_info(int argc, char* argv[]) {
    std::string host;
    std::string port;
    std::string launch_id;
    SubprocessRegistrationInfo registration;

    // argv[0] is the executable path; the remaining pairs configure the child.
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (index + 1 >= argc) {
            throw std::runtime_error("missing value for " + argument);
        }

        ++index;
        if (argument == "--parent-registration-host") {
            host = argv[index];
        } else if (argument == "--parent-registration-port") {
            port = argv[index];
        } else if (argument == "--launch-id") {
            launch_id = argv[index];
        } else if (argument == "--caf-scheduler-policy") {
            registration.scheduler_policy_ = argv[index];
            if (!is_scheduler_policy(registration.scheduler_policy_)) {
                throw std::runtime_error(argument + " requires sharing or stealing");
            }
        } else if (argument == "--caf-scheduler-threads") {
            registration.scheduler_threads_ = static_cast<std::size_t>(
                parse_unsigned_argument(argv[index], argument,
                                        std::numeric_limits<std::size_t>::max()));
            if (registration.scheduler_threads_ == 0) {
                throw std::runtime_error(argument + " requires a positive integer");
            }
        } else {
            throw std::runtime_error("unknown argument '" + argument + "'");
        }
    }

    if (host.empty()) {
        throw std::runtime_error("missing --parent-registration-host");
    }
    if (port.empty()) {
        throw std::runtime_error("missing --parent-registration-port");
    }
    if (launch_id.empty()) {
        throw std::runtime_error("missing --launch-id");
    }

    const std::uint64_t port_value =
        parse_unsigned_argument(port, "--parent-registration-port",
                                std::numeric_limits<std::uint16_t>::max());
    if (port_value == 0) {
        throw std::runtime_error("invalid --parent-registration-port value '0'");
    }

    registration.host_ = std::move(host);
    registration.port_ = static_cast<std::uint16_t>(port_value);
    registration.launch_id_ =
        parse_unsigned_argument(launch_id, "--launch-id",
                                std::numeric_limits<std::uint64_t>::max());
    return registration;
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
                                      std::optional<int> wait_status) {
    std::string failure_message = message;

    // Decode the POSIX status only after waitpid has reaped the child
    if (wait_status.has_value()) {
        if (WIFEXITED(*wait_status)) {
            failure_message += "; subprocess exited with code " +
                               std::to_string(WEXITSTATUS(*wait_status));
        } else if (WIFSIGNALED(*wait_status)) {
            failure_message += "; subprocess was terminated by signal " +
                               std::to_string(WTERMSIG(*wait_status));
        }
    }

    const std::string stderr_text = read_file_prefix(paths.stderr_path_, 2000);
    if (!stderr_text.empty()) {
        failure_message += ": " + stderr_text;
    }
    failure_message += "; subprocess stdout log: " + paths.stdout_path_.string();
    failure_message += "; subprocess stderr log: " + paths.stderr_path_.string();
    return failure_message;
}

pid_t spawn_subprocess(const std::string& executable,
                       std::uint16_t subprocess_registration_port, std::uint64_t launch_id,
                       const SubprocessPaths& subprocess_paths,
                       const std::string& scheduler_policy, std::size_t scheduler_threads) {
    // Keep the complete parent-to-child command-line contract beside its child parser
    // posix_spawn receives these strings directly as argv without invoking a shell
    std::vector<std::string> argument_storage{
        executable,
        "--parent-registration-host",
        subprocess_registration_host,
        "--parent-registration-port",
        std::to_string(subprocess_registration_port),
        "--launch-id",
        std::to_string(launch_id),
        "--caf-scheduler-policy",
        scheduler_policy,
        "--caf-scheduler-threads",
        std::to_string(scheduler_threads),
    };

    std::vector<char*> argument_pointers;
    argument_pointers.reserve(argument_storage.size() + 1);
    for (std::string& argument : argument_storage) {
        argument_pointers.push_back(argument.data());
    }
    argument_pointers.push_back(nullptr);

    posix_spawn_file_actions_t file_actions;
    int error_number = posix_spawn_file_actions_init(&file_actions);
    if (error_number != 0) {
        throw std::system_error(error_number, std::generic_category(),
                                "failed to initialize subprocess file actions");
    }

    // Redirect stdout and stderr without executing library code after a fork
    error_number = posix_spawn_file_actions_addopen(&file_actions, STDOUT_FILENO,
                                                    subprocess_paths.stdout_path_.c_str(),
                                                    O_WRONLY | O_CREAT | O_TRUNC, 0666);
    // A zero return means stdout setup succeeded, so stderr setup can proceed
    if (error_number == 0) {
        error_number =
            posix_spawn_file_actions_addopen(&file_actions, STDERR_FILENO,
                                             subprocess_paths.stderr_path_.c_str(),
                                             O_WRONLY | O_CREAT | O_TRUNC, 0666);
    }
    if (error_number != 0) {
        posix_spawn_file_actions_destroy(&file_actions);
        throw std::system_error(error_number, std::generic_category(),
                                "failed to configure subprocess diagnostics");
    }

    // posix_spawn returns only after creating the child or reporting a launch error
    pid_t subprocess_pid = -1;
    error_number = ::posix_spawn(&subprocess_pid, executable.c_str(), &file_actions,
                                 nullptr, argument_pointers.data(), ::environ);
    const int destroy_error = posix_spawn_file_actions_destroy(&file_actions);
    if (error_number != 0) {
        throw std::system_error(error_number, std::generic_category(),
                                "failed to launch subprocess");
    }
    if (destroy_error != 0) {
        // Release the created child before reporting the local file-action error
        try_to_terminate_and_reap_child_process(subprocess_pid);
        throw std::system_error(destroy_error, std::generic_category(),
                                "failed to destroy subprocess file actions");
    }

    // Ownership of this process identifier transfers to the process manager
    return subprocess_pid;
}

std::optional<int> poll_for_child_process_exit_status(pid_t subprocess_pid) {
    int wait_status = 0;
    while (true) {
        const pid_t wait_result = ::waitpid(subprocess_pid, &wait_status, WNOHANG);
        // The matching process identifier means waitpid reaped the exact child
        if (wait_result == subprocess_pid) {
            return wait_status;
        }
        // A zero result means the child is still running
        if (wait_result == 0) {
            return std::nullopt;
        }
        // Retry when a signal interrupted waitpid before it observed the child
        if (errno == EINTR) {
            continue;
        }
        // Report ECHILD and other wait failures to the owning lifecycle state
        throw std::system_error(errno, std::generic_category(),
                                "failed to poll subprocess exit");
    }
}

void send_sigkill_to_child_process(pid_t subprocess_pid) {
    // ESRCH also permits waitpid polling because no running process received the signal
    if (::kill(subprocess_pid, SIGKILL) == 0 || errno == ESRCH) {
        return;
    }
    throw std::system_error(errno, std::generic_category(),
                            "failed to force subprocess termination");
}

} // namespace

ProcessManager::Child::~Child() {
    exit_poll_.dispose();
    job_monitor_.dispose();
    if (pid_) {
        try_to_terminate_and_reap_child_process(*pid_);
    }
}

caf::actor ProcessManager::local_actor(std::uint64_t id) const {
    if (id == 0) {
        return caf::actor_cast<caf::actor>(self_);
    }
    // A child can exit while the ranks are connecting.
    auto entry = children_.find(id);
    return entry == children_.end() ? caf::actor{} : entry->second.simulation_unit_actor_;
}

caf::behavior ProcessManager::make_behavior() {
    return {
#ifdef MIAOW_USE_PMIX
        // Install the coordinator monitor before confirming the reverse connection
        [this](caf::get_atom, caf::actor coordinator_actor) {
            self_->monitor(coordinator_actor, [this](const caf::error& reason) {
                if (reason) {
                    DistributedRuntime::abort("Lost connection to rank 0: " +
                                              caf::to_string(reason));
                }
                self_->quit(reason);
            });
            return distributed_->rank();
        },
        // During orderly shutdown, the coordinator manager always exits first
        [this](caf::monitor_atom, ProcessRank rank, caf::actor manager_actor) {
            self_->monitor(manager_actor, [rank](const caf::error& reason) {
                DistributedRuntime::abort("Lost connection to rank " +
                                          std::to_string(rank) + ": " +
                                          caf::to_string(reason));
            });
        },
        [this](caf::connect_atom, std::string host, std::uint16_t port,
               std::uint64_t local_id, std::uint64_t remote_id,
               ProcessRank peer_rank) -> caf::result<caf::pong_atom> {
            auto reply = self_->make_response_promise<caf::pong_atom>();
            auto introduce = [this, reply, local_id, remote_id](caf::actor peer) mutable {
                // Each manager must deserialize the other child handle over the
                // direct connection so CAF learns the route in both directions.
                caf::actor local = local_actor(local_id);
                if (!local) {
                    reply.deliver(caf::make_error(caf::sec::request_receiver_down));
                    return;
                }
                self_->mail(caf::ping_atom_v, local, remote_id)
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
            if (distributed_->rank() == 0) {
                introduce(distributed_->process_manager_actors_[peer_rank]);
                return reply;
            }
            if (distributed_->session_.listen_address_) {
                host = distributed_->session_.listen_address_;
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
        [this](caf::spawn_atom, TaskExecutorId executor, SimulationUnitId unit_id,
               const std::string& directory, std::uint64_t launch_id) {
            return spawn(executor, unit_id, directory,
                         caf::actor_cast<caf::actor>(self_->current_sender()), launch_id);
        },
        [this](caf::spawn_atom, TaskExecutorId executor, caf::actor parent_actor,
               std::uint64_t launch_id) {
            return spawn(executor, 0, {}, std::move(parent_actor), launch_id);
        },
        [this](register_subprocess_unit_atom, std::uint64_t launch_id, caf::actor unit) {
            auto entry = children_.find(launch_id);
            if (entry == children_.end() || entry->second.stopping_ ||
                entry->second.simulation_unit_actor_) {
                return;
            }
            Child& child = entry->second;
            if (std::chrono::steady_clock::now() >= *child.deadline_) {
                return; // The pending poll will terminate the late child.
            }
            child.exit_poll_.dispose();
            child.simulation_unit_actor_ = unit;
            self_->monitor(unit, [this, launch_id](const caf::error& reason) {
                stop(launch_id,
                     "subprocess simulation unit terminated: " + caf::to_string(reason));
            });
            child.registration_.deliver(std::move(unit), launch_id);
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
        [this](caf::close_atom) { self_->quit(); }};
}

caf::result<caf::actor, std::uint64_t>
ProcessManager::spawn(TaskExecutorId executor_id, SimulationUnitId unit_id,
                      const std::string& log_directory, caf::actor parent_actor,
                      std::uint64_t launch_id) {
    const auto entry = registry_->registrations_.find(executor_id);
    if (entry == registry_->registrations_.end()) {
        return caf::make_error(caf::sec::invalid_argument,
                               "unknown TaskExecutorId: " + std::to_string(executor_id));
    }
    if (std::holds_alternative<TaskExecutorRegistry::TaskExecutorFactory>(entry->second)) {
        // Construct executors on the simulation unit so a factory error affects only it.
        auto factory = [registry = registry_, entry] {
            return std::get<TaskExecutorRegistry::TaskExecutorFactory>(entry->second)();
        };
        caf::actor unit =
            self_->spawn(caf::actor_from_state<SimulationUnit>, std::move(factory),
                         parent_actor, distributed_ ? std::uint64_t{0} : launch_id);
        if (distributed_) {
            self_->monitor(unit, [parent_actor, unit_id](const caf::error& reason) {
                caf::anon_mail(unit_exit_atom_v, unit_id, reason).send(parent_actor);
            });
        }
        return {std::move(unit), std::uint64_t{0}};
    }

    if (!distributed_) {
        return caf::make_error(caf::sec::invalid_argument,
                               "a child requires an in-process executor");
    }
    const auto& registration =
        std::get<TaskExecutorRegistry::SubprocessRegistration>(entry->second);
    Child& child = children_[launch_id];
    child.unit_id_ = unit_id;
    child.job_actor_ = std::move(parent_actor);
    child.job_monitor_ =
        self_->monitor(child.job_actor_,
                       [this, launch_id](const caf::error&) { stop(launch_id); });
    try {
        child.paths_ = make_subprocess_paths(log_directory, unit_id);
        child.pid_ =
            spawn_subprocess(registration.executable_, distributed_->subprocess_port_,
                             launch_id, *child.paths_, registration.scheduler_policy_,
                             registration.scheduler_threads_);
        child.deadline_ = std::chrono::steady_clock::now() + subprocess_startup_timeout;
    } catch (const std::exception& exception) {
        std::string reason =
            child.paths_
                ? format_subprocess_failure(exception.what(), *child.paths_, std::nullopt)
                : exception.what();
        children_.erase(launch_id);
        return caf::make_error(caf::sec::request_receiver_down, std::move(reason));
    }
    child.registration_ = self_->make_response_promise<caf::actor, std::uint64_t>();
    auto reply = child.registration_;
    poll_exit(launch_id);
    return reply;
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
    child.exit_poll_.dispose();

    // One deadline covers the active call, executor destruction, and process exit.
    if (child.simulation_unit_actor_ && shutdown_grace_period_.count() > 0) {
        child.deadline_ = std::chrono::steady_clock::now() + shutdown_grace_period_;
        caf::anon_mail(shutdown_atom_v).urgent().send(child.simulation_unit_actor_);
    } else {
        child.deadline_ = std::chrono::steady_clock::now();
    }
    poll_exit(id);
}

// Check for early exit during startup and for process termination during shutdown.
void ProcessManager::poll_exit(std::uint64_t id) {
    Child& child = children_.at(id);
    try {
        if (const auto status = poll_for_child_process_exit_status(*child.pid_)) {
            finish(id, status);
            return;
        }
        if (child.deadline_ && std::chrono::steady_clock::now() >= *child.deadline_) {
            if (!child.stopping_) {
                child.stopping_ = true;
                child.failure_ = "subprocess did not register before its startup deadline";
            }
            send_sigkill_to_child_process(*child.pid_);
            child.deadline_.reset();
        }
    } catch (const std::system_error& error) {
        if (error.code().value() == ECHILD) {
            finish(id, std::nullopt);
            return;
        }
        // Keep ownership of this PID and keep serving the other children.
        child.failure_ = error.what();
    }
    child.exit_poll_ =
        self_->run_delayed(subprocess_exit_poll_interval, [this, id] { poll_exit(id); });
}

// Wait for OS process exit before returning the job's task slot.
void ProcessManager::finish(std::uint64_t id, std::optional<int> wait_status) {
    Child& child = children_.at(id);
    child.pid_.reset();
    if (!child.stopping_) {
        child.failure_ = "subprocess exited before registration";
    }
    caf::error reason;
    if (!child.failure_.empty()) {
        reason = caf::make_error(caf::sec::request_receiver_down,
                                 format_subprocess_failure(child.failure_, *child.paths_,
                                                           wait_status));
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
    if (subprocess_executable.empty()) {
        throw std::invalid_argument("subprocess executable must be non-empty");
    }

    if (!core::is_scheduler_policy(scheduler_policy)) {
        throw std::invalid_argument(
            "subprocess scheduler policy must be sharing or stealing");
    }
    if (scheduler_threads == 0) {
        throw std::invalid_argument("subprocess scheduler thread count must be positive");
    }

    const TaskExecutorId task_executor_id = next_task_executor_id_++;
    registrations_.emplace(task_executor_id,
                           SubprocessRegistration{std::move(subprocess_executable),
                                                  std::move(scheduler_policy),
                                                  scheduler_threads});
    return task_executor_id;
}

int run_subprocess_worker(int argc, char* argv[], const TaskExecutorRegistry& registry,
                          TaskExecutorId executor) {
    try {
        // argv carries IPC settings; task data arrives over CAF
        const core::SubprocessRegistrationInfo registration =
            core::parse_subprocess_registration_info(argc, argv);

        RuntimeOptions options;
        options.caf_scheduler_threads_ = registration.scheduler_threads_;
        options.caf_scheduler_policy_ = registration.scheduler_policy_;
        Runtime runtime(registry, options, true);
        caf::actor_system& system = *runtime.actor_system_;
        const auto parent =
            system.middleman().remote_actor(registration.host_, registration.port_);
        if (!parent) {
            throw std::runtime_error("failed to connect to parent process manager: " +
                                     caf::to_string(parent.error()));
        }

        caf::scoped_actor self{system};
        self->mail(caf::spawn_atom_v, executor, *parent, registration.launch_id_)
            .request(runtime.process_manager_actor_, caf::infinite)
            .receive(
                [&](caf::actor unit, std::uint64_t) {
                    self->monitor(unit);
                    self->receive([](const caf::down_msg& down) {
                        if (down.reason) {
                            throw std::runtime_error(caf::to_string(down.reason));
                        }
                    });
                },
                [](const caf::error& reason) {
                    throw std::runtime_error(caf::to_string(reason));
                });
        return 0;
    } catch (const std::exception& exception) {
        core::write_subprocess_error(exception.what());
        return 1;
    } catch (...) {
        core::write_subprocess_error("unknown exception");
        return 1;
    }
}

} // namespace miaow
