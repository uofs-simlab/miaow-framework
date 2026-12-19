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

#include <caf/actor_registry.hpp>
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

// CAF actor messages require core and MIAOW meta objects
void initialize_subprocess_caf() {
    caf::core::init_global_meta_objects();
    caf::init_global_meta_objects<caf::id_block::miaow_module>();
    caf::init_global_meta_objects<caf::id_block::miaow_internal_module>();
    caf::io::middleman::init_global_meta_objects();
}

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
    caf::actor_id launch_id_{0};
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
                                std::numeric_limits<caf::actor_id>::max());
    return registration;
}

} // namespace

// CAF drops the supervisor's registry entry when the supervisor exits.
caf::behavior subprocess_registration(caf::event_based_actor* self) {
    return {[self](register_subprocess_unit_atom, caf::actor_id id, caf::actor unit) {
        if (caf::actor supervisor = self->system().registry().get<caf::actor>(id)) {
            self->mail(register_subprocess_unit_atom_v, std::move(unit)).send(supervisor);
        }
    }};
}

namespace {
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
                       std::uint16_t subprocess_registration_port, caf::actor_id launch_id,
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

    // Ownership of this process identifier transfers to the subprocess_actor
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

// Adapt a custom executable's handler to the same executor interface as native units.
class SubprocessTaskExecutor final : public TaskExecutor {
  public:
    explicit SubprocessTaskExecutor(
        std::function<caf::result<TaskResult>(const Task&)> handler)
        : handler_(std::move(handler)) {}

    caf::result<TaskResult> execute(const Task& task) override {
        try {
            return handler_(task);
        } catch (...) {
            return make_failed_task_result(std::current_exception(),
                                           "Subprocess task error");
        }
    }

  private:
    std::function<caf::result<TaskResult>(const Task&)> handler_;
};

} // namespace

Subprocess::Subprocess(caf::event_based_actor* self,
                       TaskExecutorRegistry::SubprocessRegistration registration,
                       std::uint16_t port, std::chrono::milliseconds task_timeout,
                       std::chrono::milliseconds grace_period, std::string log_directory,
                       caf::actor job_actor)
    : self_(self), registration_(std::move(registration)), task_timeout_(task_timeout),
      port_(port), grace_period_(grace_period), log_directory_(std::move(log_directory)) {
    self_->monitor(job_actor, [this](const caf::error&) { stop(); });
}

Subprocess::~Subprocess() {
    if (pid_) {
        try_to_terminate_and_reap_child_process(*pid_);
    }
}

caf::behavior Subprocess::make_behavior() {
    // Keep the rank's actor handle reachable by peers. The child receives the
    // same task and producer handles as an in-process simulation unit.
    return {[this](caf::get_atom, TaskId id, Task task,
                   std::vector<std::tuple<std::size_t, TaskId, caf::actor>> inputs,
                   bool collect) -> caf::result<TaskResult> {
                if (stopping_) {
                    return caf::sec::request_receiver_down;
                }
                if (!task.task_output_dir_.empty()) {
                    task.task_output_dir_ = std::filesystem::absolute(task.task_output_dir_)
                                                .lexically_normal()
                                                .string();
                }
                const SimulationUnitId unit_id = task.unit_id_;
                active_task_ = id;
                auto reply = self_->make_response_promise<TaskResult>();
                auto dispatch = [this, id, task = std::move(task),
                                 inputs = std::move(inputs), collect, reply]() mutable {
                    dispatch_task(id, std::move(task), std::move(inputs), collect, reply);
                };
                if (simulation_unit_actor_) {
                    dispatch();
                } else {
                    first_dispatch_ = std::move(dispatch);
                    start(unit_id);
                }
                return reply;
            },
            [this](register_subprocess_unit_atom, caf::actor unit) {
                if (stopping_ || !first_dispatch_) {
                    return;
                }
                simulation_unit_actor_ = std::move(unit);
                self_->monitor(simulation_unit_actor_, [this](const caf::error& reason) {
                    stop("subprocess simulation unit terminated: " +
                         caf::to_string(reason));
                });
                auto dispatch = std::exchange(first_dispatch_, {});
                dispatch();
            },
            // A task with input references starts its timer once the child resolves them.
            [this](execute_task_atom, TaskId id) {
                if (active_task_ == id && !stopping_ && !deadline_) {
                    start_task_timer(id);
                }
            },
            [this](task_timeout_atom, TaskId id) {
                if (active_task_ == id) {
                    stop("subprocess task failed: request_timeout");
                }
            },
            [this](fetch_output_atom, TaskId producer) {
                // Keep the promise here so a killed child cannot strand the consumer.
                auto reply =
                    self_->make_response_promise<std::optional<caf::config_value>>();
                self_->mail(fetch_output_atom_v, producer)
                    .request(simulation_unit_actor_, caf::infinite)
                    .then(
                        [reply](std::optional<caf::config_value> value) mutable {
                            reply.deliver(std::move(value));
                        },
                        [reply](const caf::error& error) mutable { reply.deliver(error); });
                return reply;
            },
            [this](release_output_atom, TaskId producer) {
                self_->mail(release_output_atom_v, producer).send(simulation_unit_actor_);
            },
            [this](subprocess_startup_timeout_atom) {
                if (!simulation_unit_actor_) {
                    stop("subprocess did not register before its startup deadline");
                }
            },
            [this](shutdown_atom) { stop(); },
            [this](poll_subprocess_exit_atom) { poll_exit(); }};
}

void Subprocess::start_task_timer(TaskId id) {
    deadline_ = self_->mail(task_timeout_atom_v, id).delay(task_timeout_).send(self_);
}

// Same-unit references resolve inside the child without a round trip to this rank.
void Subprocess::dispatch_task(
    TaskId id, Task task, std::vector<std::tuple<std::size_t, TaskId, caf::actor>> inputs,
    bool collect, caf::typed_response_promise<TaskResult> reply) {
    for (auto& [index, producer, owner] : inputs) {
        if (owner == self_) {
            owner = simulation_unit_actor_;
        }
    }
    if (inputs.empty()) {
        start_task_timer(id);
    }
    self_->mail(caf::get_atom_v, id, std::move(task), std::move(inputs), collect)
        .request(simulation_unit_actor_, caf::infinite)
        .then(
            [this, reply](TaskResult result) mutable {
                if (stopping_) {
                    return;
                }
                deadline_.dispose();
                active_task_.reset();
                if (result.record_.status_ == TaskStatus::failed) {
                    keep_logs_ = true;
                    result.record_.message_ =
                        format_subprocess_failure(result.record_.message_, *paths_,
                                                  std::nullopt);
                }
                reply.deliver(std::move(result));
            },
            [this, reply](const caf::error& error) mutable {
                if (stopping_) {
                    return;
                }
                if (error == caf::sec::request_receiver_down ||
                    error == caf::sec::request_timeout ||
                    error == caf::sec::broken_promise) {
                    stop("subprocess actor request failed: " + caf::to_string(error));
                    return;
                }
                deadline_.dispose();
                active_task_.reset();
                reply.deliver(error);
            });
}

void Subprocess::start(SimulationUnitId unit_id) {
    // One supervisor owns one child. Its CAF actor ID identifies that launch.
    self_->system().registry().put(self_->id(), caf::actor_cast<caf::actor>(self_));
    try {
        paths_ = make_subprocess_paths(log_directory_, unit_id);
        pid_ = spawn_subprocess(registration_.executable_, port_, self_->id(), *paths_,
                                registration_.scheduler_policy_,
                                registration_.scheduler_threads_);
        self_->mail(subprocess_startup_timeout_atom_v)
            .delay(subprocess_startup_timeout)
            .send(self_);
    } catch (const std::exception& exception) {
        stop(exception.what());
    }
}

void Subprocess::stop(std::string failure) {
    if (stopping_) {
        return;
    }
    stopping_ = true;
    failure_ = std::move(failure);
    deadline_.dispose();
    keep_logs_ = keep_logs_ || active_task_.has_value();
    if (!pid_) {
        finish(std::nullopt);
        return;
    }

    // One deadline covers the active call, executor destruction, and process exit.
    if (simulation_unit_actor_ && grace_period_.count() > 0) {
        shutdown_deadline_ = std::chrono::steady_clock::now() + grace_period_;
        caf::anon_mail(shutdown_atom_v).urgent().send(simulation_unit_actor_);
    } else {
        send_sigkill_to_child_process(*pid_);
    }
    poll_exit();
}

void Subprocess::poll_exit() {
    try {
        if (const auto status = poll_for_child_process_exit_status(*pid_)) {
            finish(status);
            return;
        }
        if (shutdown_deadline_ && std::chrono::steady_clock::now() >= *shutdown_deadline_) {
            send_sigkill_to_child_process(*pid_);
            shutdown_deadline_.reset();
        }
        self_->mail(poll_subprocess_exit_atom_v)
            .delay(subprocess_exit_poll_interval)
            .send(self_);
    } catch (const std::system_error& error) {
        if (error.code().value() != ECHILD) {
            throw;
        }
        finish(std::nullopt);
    }
}

// Notify the job only after the process has exited and diagnostics are complete.
void Subprocess::finish(std::optional<int> wait_status) {
    pid_.reset();
    if (!failure_.empty()) {
        if (paths_) {
            failure_ = format_subprocess_failure(failure_, *paths_, wait_status);
        }
        self_->quit(caf::make_error(caf::sec::request_receiver_down, failure_));
        return;
    }
    if (paths_ && !keep_logs_) {
        remove_subprocess_files(*paths_);
    }
    self_->quit();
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

int run_subprocess_worker(
    int argc, char* argv[],
    std::function<caf::result<TaskResult>(const Task&)> task_handler) {
    try {
        // argv carries IPC settings; task data arrives over CAF
        core::initialize_subprocess_caf();
        const core::SubprocessRegistrationInfo registration =
            core::parse_subprocess_registration_info(argc, argv);

        // Apply the child scheduler settings before starting the actor system
        caf::actor_system_config config;
        config.set("caf.scheduler.max-threads", registration.scheduler_threads_);
        config.set("caf.scheduler.policy", registration.scheduler_policy_);
        config.load<caf::io::middleman>();
        caf::actor_system actor_system(config);

        caf::expected<caf::actor> subprocess_registration_actor =
            actor_system.middleman().remote_actor(registration.host_, registration.port_);
        if (!subprocess_registration_actor) {
            throw std::runtime_error("failed to connect to parent registration actor: " +
                                     caf::to_string(subprocess_registration_actor.error()));
        }

        // Only the child constructs the executor and retains the unit's outputs.
        const caf::actor simulation_unit_actor = actor_system.spawn(
            caf::actor_from_state<SimulationUnit>,
            [handler = std::move(task_handler)]() mutable {
                return std::make_unique<core::SubprocessTaskExecutor>(std::move(handler));
            },
            std::nullopt, *subprocess_registration_actor);
        caf::scoped_actor self{actor_system};
        self->mail(core::register_subprocess_unit_atom_v, registration.launch_id_,
                   simulation_unit_actor)
            .send(*subprocess_registration_actor);
        self->wait_for(simulation_unit_actor);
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
