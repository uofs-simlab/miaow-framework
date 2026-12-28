#pragma once

#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <deque>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <caf/actor.hpp>
#include <caf/behavior.hpp>
#include <caf/disposable.hpp>
#include <caf/typed_response_promise.hpp>
#include <caf/actor_system.hpp>
#include <caf/actor_system_config.hpp>
#include <caf/config_value.hpp>
#include <caf/result.hpp>
#include <caf/type_id.hpp>

#include "miaow_bmi_program.hpp"

namespace miaow {

class Job;
class SimulationUnit;
class Workflow;
enum class DynamicBmiBackend;

namespace core {
class ProcessManager;
class PmixSession;
struct TaskGraph;

// Runtime-local lookup key allocated before a root workflow actor exists
using WorkflowRequestId = std::uint64_t;
} // namespace core

/**
 * @brief Monotonic identifier assigned to each registered `TaskExecutor`.
 */
using TaskExecutorId = std::uint64_t;

/// Zero-based rank assigned to a process by PMIx. Rank zero coordinates the run.
using ProcessRank = std::uint32_t;

/**
 * @brief Zero-based task index within one job; callers supply the owning job.
 */
using TaskId = std::uint64_t;

/**
 * @brief Zero-based unit index within one job; IDs are never reused within that job.
 */
using SimulationUnitId = std::uint64_t;

/**
 * @brief Runtime-local identifier assigned when a job is submitted.
 */
using JobId = std::uint64_t;

/**
 * @brief Identifier for a direct child job or workflow, local to its parent workflow.
 *
 * Jobs and workflows submitted by the same parent share one ID sequence. Each parent
 * has its own sequence, independent of the runtime-wide JobId assigned to each job.
 */
using WorkflowChildId = std::uint64_t;

struct TaskOutputReference;

/// A non-owning reference to a simulation unit in one job.
class UnitHandle {
  public:
    UnitHandle() = default;
    SimulationUnitId id() const {
        return id_;
    }

    bool operator==(const UnitHandle& other) const {
        return id_ == other.id_ && !owner_.owner_before(other.owner_) &&
               !other.owner_.owner_before(owner_);
    }

  private:
    friend class Job;
    friend class TaskHandle;
    friend struct Task;
    UnitHandle(const std::shared_ptr<core::TaskGraph>& owner, SimulationUnitId id)
        : owner_(owner), id_(id) {}

    std::weak_ptr<core::TaskGraph> owner_;
    SimulationUnitId id_{0};
};

/// A non-owning task reference that follows its job across moves and submission.
class TaskHandle {
  public:
    TaskHandle() = default;
    TaskId id() const {
        return id_;
    }
    UnitHandle unit() const {
        return unit_;
    }
    bool operator==(const TaskHandle&) const = default;

    /// Supply this task's result to a later task and infer the prerequisite.
    TaskOutputReference output() const;

    /// Deliver the result to the controller. Call before dispatch.
    void request_output() const;

    /// Release task data after the producer and all specified consumers finish.
    void release_after(const TaskHandle& consumer) const;
    void release_after(const std::vector<TaskHandle>& consumers) const;

    /// Release task data after its completion callback, preserving the record.
    void release_on_completion() const;

  private:
    friend class Job;
    friend struct Task;
    TaskHandle(UnitHandle unit, TaskId id) : unit_(std::move(unit)), id_(id) {}
    TaskId id_for(const std::weak_ptr<core::TaskGraph>& owner) const;
    std::shared_ptr<core::TaskGraph> graph() const;

    UnitHandle unit_;
    TaskId id_{0};
};

/// A positional argument referring to a producer in the same job.
struct TaskOutputReference {
    TaskHandle producer_;
};

inline TaskOutputReference TaskHandle::output() const {
    return {*this};
}

/// A task accepts an executor operation name or a complete BMI program.
template <class T>
concept TaskOperation = std::convertible_to<T, std::string> || std::same_as<T, BmiProgram>;

/**
 * @brief Input payload routed to one registered task executor.
 *
 * Arguments in `args_` are positional and interpreted by the concrete `TaskExecutor`
 * implementation inside `TaskExecutor::execute()`.
 */
struct Task {
    /// Named operation interpreted by the unit's executor
    std::string operation_;

    /// Job-scoped unit that executes this operation
    SimulationUnitId unit_id_{0};

    /// Generic arguments for this task to pass into `TaskExecutor::execute()`.
    /// File paths shared between processes should be absolute and accessible
    /// from the execution node.
    std::vector<caf::config_value> args_;

    /// BMI instructions, omitted when the receiving unit has cached them.
    std::optional<BmiProgram> program_;

    /// Earlier task IDs in this job that must all succeed before dispatch
    /// Used only by the parent job; not sent to executors
    std::vector<TaskId> dependencies_;

    /// Map from indices in args_ (0 = first argument) to producer task IDs
    /// The consuming unit obtains these values from their producers before execution.
    std::map<std::size_t, TaskId> output_references_;

    /// Send the task output to the job before its completion callback runs.
    bool deliver_output_to_job_{false};

    /// Optional artifact directory. Job::add_task resolves it against the caller's
    /// working directory. The executor is responsible for creating the directory.
    std::string task_output_dir_;

    /// Construct an empty task
    Task() = default;

    /// Construct an operation for a unit, including controller-generated work
    Task(const UnitHandle& unit, std::string operation,
         std::vector<caf::config_value> args = {})
        : operation_(std::move(operation)), unit_id_(unit.id_), args_(std::move(args)),
          owner_(unit.owner_) {}

    /// Convert positional operation arguments into config values
    template <class... Args>
    Task(const UnitHandle& unit, std::string operation, Args... args)
        : Task(unit, std::move(operation)) {
        append_arguments(std::move(args)...);
    }

    /// Submit a program with the same positional inputs as other operations.
    template <class... Args>
    Task(const UnitHandle& unit, std::same_as<BmiProgram> auto program, Args... inputs)
        : operation_("sequence"), unit_id_(unit.id_), program_(std::move(program)),
          owner_(unit.owner_) {
        // A single CAF list is one array input, not the full task argument vector.
        append_arguments(std::move(inputs)...);
    }

    /// Construct an operation with explicit success prerequisites
    template <TaskOperation Operation, class... Args>
    Task(const UnitHandle& unit, const std::vector<TaskHandle>& dependencies,
         Operation operation, Args... args)
        : Task(unit, std::move(operation), std::move(args)...) {
        dependencies_.reserve(dependencies.size());
        for (const TaskHandle& dependency : dependencies) {
            dependencies_.push_back(dependency.id_for(owner_));
        }
    }

    /// Construct an operation with one success prerequisite
    template <TaskOperation Operation, class... Args>
    Task(const UnitHandle& unit, const TaskHandle& dependency, Operation operation,
         Args... args)
        : Task(unit, std::move(operation), std::move(args)...) {
        dependencies_.push_back(dependency.id_for(owner_));
    }

    /**
     * @brief Return a pointer to a string at a given positional argument index.
     * @param arg_index Positional argument index.
     * @return Pointer to string value, or null if missing or not a string.
     */
    const std::string* string_arg(std::size_t arg_index) const {
        if (arg_index >= args_.size()) {
            return nullptr;
        }
        return caf::get_if<std::string>(&args_[arg_index]);
    }

  private:
    friend class Job;
    friend class BmiTaskExecutor;
    template <class Inspector> friend bool inspect(Inspector&, Task&);

    // Parent-side identity checked at admission. Never serialized to a worker.
    std::weak_ptr<core::TaskGraph> owner_;

    // Unit-local key sent with the first program and each reuse.
    std::optional<std::size_t> program_id_;

    template <class... Args> void append_arguments(Args... args) {
        args_.reserve(sizeof...(Args));
        const auto append_argument = [this](auto value) {
            if constexpr (std::same_as<decltype(value), TaskOutputReference>) {
                output_references_.emplace(args_.size(), value.producer_.id_for(owner_));
                args_.emplace_back();
            } else {
                args_.emplace_back(std::move(value));
            }
        };
        (append_argument(std::move(args)), ...);
    }
};

/**
 * @brief Per-task completion status.
 */
enum class TaskStatus : std::uint8_t {
    /// Task execution completed successfully
    succeeded = 0,

    /// Task execution terminated with a failure
    failed = 1,
};

/**
 * @brief Convert a `TaskStatus` to its lowercase string value.
 * @param status `TaskStatus` enum value.
 * @return `"succeeded"` or `"failed"`, according to `status`.
 */
inline std::string task_status_to_string(TaskStatus status) {
    if (status == TaskStatus::succeeded) {
        return "succeeded";
    }
    return "failed";
}

/// Completion information retained for a task in JobRecord::task_records_.
struct TaskRecord {
    /// Whether the task succeeded or failed.
    TaskStatus status_{TaskStatus::failed};

    /// Human-readable description of completion or the reason for failure.
    std::string message_;

    /// Application-defined paths to files produced by the task.
    std::vector<std::string> artifact_paths_;
};

/// An executor returns its completion record and the value produced by this operation.
struct TaskResult {
    /// Status, message, and artifact paths reported to the job.
    TaskRecord record_;

    /// Value a dependent task can use through TaskHandle::output(). A controller can read
    /// it with Job::output() if it called TaskHandle::request_output() before dispatch.
    caf::config_value output_;

    /// Construct a failed result with an empty message and null output.
    TaskResult() = default;

    /// Report completion with a null output and optional paths to task artifacts.
    TaskResult(TaskStatus status, std::string message,
               std::vector<std::string> artifact_paths = {})
        : record_{status, std::move(message), std::move(artifact_paths)} {}

    /// Report completion with a structured output and optional paths to task artifacts.
    TaskResult(TaskStatus status, std::string message, caf::config_value output,
               std::vector<std::string> artifact_paths = {})
        : record_{status, std::move(message), std::move(artifact_paths)},
          output_(std::move(output)) {}

  private:
    friend class SimulationUnit;
    friend class Job;

    // Only local replies share the job's steady clock. These times are deliberately
    // omitted from the CAF wire format.
    std::chrono::steady_clock::time_point execution_start_{};
    std::chrono::steady_clock::time_point execution_end_{};
};

/**
 * @brief Monotonic event offsets from job start, in nanoseconds.
 */
struct TaskTiming {
    /// Dispatch offset; -1 if the task has not dispatched
    std::int64_t dispatch_offset_ns_{-1};

    /// First terminal result offset; -1 if the task has not finished
    std::int64_t completion_offset_ns_{-1};

    /// Entry to the synchronous in-process executor call, or -1 if unavailable.
    std::int64_t execution_start_offset_ns_{-1};

    /// Return from the same executor call, or -1 if unavailable.
    std::int64_t execution_end_offset_ns_{-1};
};

/**
 * @brief Select when a controller receives task completions and unit failures.
 */
enum class TaskGenerationPolicy {
    /// Notify after an operation completes or a unit becomes unavailable
    asynchronous,

    /// Notify when no queued or active operations remain in the current batch
    batch_synchronous,
};

/**
 * @brief Loss of one simulation unit's execution context.
 */
struct UnitFailure {
    /// Unit whose executor or process can no longer accept operations
    UnitHandle unit_;
    /// Diagnostic describing the loss of execution context
    std::string reason_;
};

/**
 * @brief Per-job policy for configuring units and responding to execution results.
 *
 * One controller belongs to each job and stays in the parent process. The job actor
 * calls controller methods serially, so members accessed only by these methods need
 * no mutex. Blocking work delays results, shutdown, and job timeouts.
 *
 * Controllers add work through Job::add_task(), in task-ID order. The runtime prepares
 * and dispatches that work after initialize() or callback() returns. With
 * batch-synchronous policy, tasks added during initialization form the first batch
 * alongside caller-provided tasks. Each callback adds the next batch. Failed tasks
 * count toward completion.
 */
class JobController {
  public:
    /// Select when the job actor calls callback()
    explicit JobController(
        TaskGenerationPolicy task_generation_policy = TaskGenerationPolicy::asynchronous)
        : task_generation_policy_{task_generation_policy} {}

    virtual ~JobController() = default;

    /// Task generation policy selected at construction
    TaskGenerationPolicy task_generation_policy() const {
        return task_generation_policy_;
    }

    /// Called once before dispatch, including when the caller supplied initial tasks
    virtual void initialize(Job&) {}

    /**
     * @brief Respond to completed tasks and unavailable simulation units.
     * @param job Job whose work and unit lifetimes the controller manages.
     * @param completed_tasks Newly completed tasks in completion order, delivered once per
     * task.
     * @param failed_units Units whose execution context is unavailable.
     *
     * Spans are borrowed for this call and must not be retained. Asynchronous callbacks
     * receive an operation completion or the tasks affected by unit loss. Batch callbacks
     * receive all completions and unit failures from the current batch.
     * The default policy fails the job on unit loss and permits reported task failures.
     * Unit loss also fails accepted tasks targeting that unit. Batch policy waits for
     * the current batch before reporting unit failures. Units are never rebuilt implicitly.
     * Look up definitions and results through Job::task() and Job::record().
     * Synthetic job-timeout results remain only in the final JobRecord.
     */
    virtual void callback(Job& job, std::span<const TaskHandle> completed_tasks,
                          std::span<const UnitFailure> failed_units);

    /**
     * @brief Return structured output for the final `JobRecord`.
     *
     * Called once by the job actor on completion, including a job timeout or an empty
     * job. Calls are serialized with callback(), and this method should
     * return promptly. Implementations may move accumulated data into the result.
     * Task-generation errors and runtime shutdown produce no final record and do not call
     * this method. Exceptions propagate through `JobHandle::get()` as job errors.
     * @return Optional scalar, list, or dictionary output; null by default.
     */
    virtual caf::config_value finalize() {
        return {};
    }

  private:
    TaskGenerationPolicy task_generation_policy_;
};

/**
 * @brief Release each simulation unit after its single task completes.
 *
 * Use for jobs with one task per unit. Successful and failed task completions both
 * remove their units; loss of a unit's execution context fails the job.
 */
class SingleTaskPerUnitController : public JobController {
  public:
    using JobController::JobController;

    /// Remove completed tasks' units, or fail the job if a unit became unavailable
    void callback(Job& job, std::span<const TaskHandle> completed_tasks,
                  std::span<const UnitFailure> failed_units) override;
};

/**
 * @brief Runtime `JobRecord` returned for one submitted job.
 */
struct JobRecord {
    /// Construct an empty job record
    JobRecord() = default;

    /**
     * @brief Construct a final `JobRecord` from indexed results, timings, and runtime.
     * @param job_id `JobId` assigned to this submitted job.
     * @param task_records Terminal results indexed by task ID.
     * @param task_timings Event offsets indexed by task ID.
     * @param run_time Job duration through controller finalization, excluding export.
     * @param output Structured output returned by the job controller.
     */
    JobRecord(JobId job_id, std::vector<std::optional<TaskRecord>> task_records = {},
              std::vector<TaskTiming> task_timings = {},
              std::chrono::duration<double> run_time = {}, caf::config_value output = {});

    /// `JobId` assigned to this submitted job
    JobId job_id_{0};

    /// Terminal results indexed by task ID; every accepted task has a result
    std::vector<std::optional<TaskRecord>> task_records_;

    /// Event offsets indexed by task ID
    std::vector<TaskTiming> task_timings_;

    /// Job duration through controller finalization, excluding report export
    std::chrono::duration<double> run_time_{};

    /// Structured output returned by JobController::finalize(); null by default
    caf::config_value output_;

    /// Git description captured at build time, or the configured version without Git
    std::string miaow_version_;
};

/**
 * @brief Build a failed `TaskResult` from a message.
 * @param message Failure message for the result.
 * @param prefix Optional diagnostic prefix prepended as `<prefix>: `.
 * @return Failed `TaskResult`.
 */
inline TaskResult make_failed_task_result(const std::string& message,
                                          const std::string& prefix = "") {
    const std::size_t prefix_end = message.find(": ");
    const bool message_has_error_prefix =
        prefix_end != std::string::npos &&
        message.substr(0, prefix_end).find("error") != std::string::npos;

    std::string result_message =
        prefix.empty() || message_has_error_prefix ? message : prefix + ": " + message;
    return TaskResult{TaskStatus::failed, std::move(result_message)};
}

/**
 * @brief Build a failed `TaskResult` from a captured exception.
 * @param exception Captured exception used to build the failure message.
 * @param prefix Optional diagnostic prefix prepended as `<prefix>: `.
 * @return Failed `TaskResult`.
 */
inline TaskResult make_failed_task_result(std::exception_ptr exception,
                                          const std::string& prefix = "") {
    if (!exception) {
        return make_failed_task_result("unknown exception", prefix);
    }

    try {
        std::rethrow_exception(exception);
    } catch (const std::exception& caught_exception) {
        return make_failed_task_result(caught_exception.what(), prefix);
    } catch (...) {
        return make_failed_task_result("unknown exception", prefix);
    }

    return make_failed_task_result("unknown exception", prefix);
}

/**
 * @brief Base class for model-specific task executors
 *
 * The only requirement of a `TaskExecutor` is that it must implement an `execute` method
 * that takes a `Task` and returns a `caf::result<TaskResult>`, which can be an immediate
 * result, a CAF error, or a delegated response. Operation failures use a failed
 * `TaskResult`; CAF errors describe request or protocol failures. The class is intended to
 * be subclassed by concrete implementations that define the specific behavior of the
 * task executor.
 */
class TaskExecutor {
  public:
    virtual ~TaskExecutor() = default;

    /**
     * @brief Execute the task executor for a single task.
     * @param task Generic `Task` arguments.
     * @return Immediate `TaskResult`, CAF error, or delegated response.
     */
    virtual caf::result<TaskResult> execute(const Task& task) = 0;
};

/**
 * @brief Registry of task executor implementations.
 *
 * Tracks `task_executor_id -> registration` mappings for runtime task routing.
 */
class TaskExecutorRegistry {
  public:
    TaskExecutorRegistry() = default;

    /**
     * @brief Register a concrete `TaskExecutor` type.
     *
     * Each activated simulation unit constructs its own `TaskExecutorType` instance.
     *
     * @tparam TaskExecutorType Concrete `TaskExecutor` type.
     * @tparam ConstructorArgs Constructor argument types for `TaskExecutorType`.
     * @param constructor_args Arguments forwarded to `TaskExecutorType` constructor.
     * @return `TaskExecutorId` assigned to this registered executor.
     */
    template <class TaskExecutorType, class... ConstructorArgs>
        requires std::derived_from<TaskExecutorType, TaskExecutor> &&
                 std::constructible_from<TaskExecutorType,
                                         const std::decay_t<ConstructorArgs>&...>
    TaskExecutorId add(ConstructorArgs... constructor_args) {
        // Store constructor arguments in a tuple
        std::tuple<std::decay_t<ConstructorArgs>...> stored_constructor_args(
            std::move(constructor_args)...);

        // Build a factory for in-process task executor instances
        TaskExecutorFactory task_executor_factory =
            [stored_constructor_args =
                 std::move(stored_constructor_args)]() -> std::unique_ptr<TaskExecutor> {
            return std::apply(
                [](const std::decay_t<ConstructorArgs>&... args)
                    -> std::unique_ptr<TaskExecutor> {
                    return std::make_unique<TaskExecutorType>(args...);
                },
                stored_constructor_args);
        };

        const TaskExecutorId task_executor_id = next_task_executor_id_++;
        registrations_.emplace(task_executor_id, std::move(task_executor_factory));
        return task_executor_id;
    }

    /**
     * @brief Register a subprocess task executor.
     *
     * Running an isolated unit requires a PMIx build and a launcher that supports
     * dynamic jobs, termination requests, and exit notifications.
     * The executable path cannot contain command-line arguments because MIAOW supplies
     * the arguments required for parent registration.
     *
     * @param subprocess_executable Non-empty path to an executable whose `main()` calls
     * `run_subprocess_worker()`.
     * @param scheduler_policy Child CAF policy: sharing or stealing.
     * @param scheduler_threads Positive number of child CAF scheduler threads.
     * @return `TaskExecutorId` assigned to this subprocess task executor.
     * @throws std::invalid_argument for an empty path or invalid scheduler settings.
     */
    TaskExecutorId add_subprocess(std::string subprocess_executable,
                                  std::string scheduler_policy = "sharing",
                                  std::size_t scheduler_threads = 1);

    /// Register the bundled BMI worker with one plugin per executor registration.
    /// Each unit starts its own child using the same scheduler options as add_subprocess().
    /// An empty worker path selects the configured build or installation executable.
    TaskExecutorId add_bmi_subprocess(DynamicBmiBackend backend, std::string plugin_path,
                                      std::string scheduler_policy = "sharing",
                                      std::size_t scheduler_threads = 1,
                                      std::string worker_path = {});

    /**
     * @brief Return true when no task executors have been registered.
     * @return true when the registry contains no task executors.
     */
    bool empty() const {
        return registrations_.empty();
    }

    /// Return whether the runtime needs a listener for subprocess workers.
    bool has_subprocess_executor() const;

  private:
    using TaskExecutorFactory = std::function<std::unique_ptr<TaskExecutor>()>;

    struct SubprocessRegistration {
        std::string executable_;
        std::string scheduler_policy_{"sharing"};
        std::size_t scheduler_threads_{1};
        std::vector<std::string> arguments_;
    };

    TaskExecutorId register_subprocess(SubprocessRegistration registration);

    using Registration = std::variant<TaskExecutorFactory, SubprocessRegistration>;

    std::unordered_map<TaskExecutorId, Registration> registrations_;
    TaskExecutorId next_task_executor_id_{1};

    friend class SimulationUnit;
    friend class core::ProcessManager;
};

/// Run one simulation unit using an in-process executor from the child's registry.
/// Pass the arguments supplied by the launching process manager unchanged.
/// The unit retains its executor across tasks. Return zero after orderly shutdown
/// or one if the worker cannot start.
int run_subprocess_worker(int argc, char* argv[], const TaskExecutorRegistry& registry,
                          TaskExecutorId executor);

/**
 * @brief Runtime options for model-independent orchestration behaviour.
 *
 * Solver-specific options should be passed in `Task` arguments.
 */
struct RuntimeOptions {
    /// Default maximum occupied task slots for jobs without an explicit limit
    std::size_t max_active_tasks_per_job() const {
        return max_active_tasks_per_job_;
    }

    /// Set the positive default limit on occupied task slots per job
    /// @throws std::invalid_argument if limit is zero.
    void set_max_active_tasks_per_job(std::size_t limit) {
        if (limit == 0) {
            throw std::invalid_argument("max_active_tasks_per_job must be positive");
        }
        max_active_tasks_per_job_ = limit;
    }

    /// Maximum occupied task slots across all jobs, if configured.
    std::optional<std::size_t> max_total_active_tasks() const {
        return max_total_active_tasks_;
    }

    /// Set a shared limit across jobs. Each job also has its own limit.
    /// Pass std::nullopt to disable the shared limit.
    /// @throws std::invalid_argument if limit is zero.
    void set_max_total_active_tasks(std::optional<std::size_t> limit) {
        if (limit && *limit == 0) {
            throw std::invalid_argument("max_total_active_tasks must be positive");
        }
        max_total_active_tasks_ = limit;
    }

    /// Parent CAF scheduler thread override. An empty value uses CAF's default.
    std::optional<std::size_t> caf_scheduler_threads_;

    /// Parent CAF scheduler policy override (sharing or stealing).
    /// An empty value uses CAF's default.
    std::optional<std::string> caf_scheduler_policy_;

    /// Task response timeout after referenced inputs are ready. Expiry makes the unit
    /// unavailable. In-process calls retain capacity until execute() returns.
    std::chrono::milliseconds task_request_timeout_;

    /// Job timeout; expiry marks unfinished tasks as failed and requests unit shutdown.
    /// Delivery waits for cleanup; in-process calls are not interrupted.
    std::chrono::milliseconds job_request_timeout_;

    /// Root for run directories containing job records and subprocess diagnostics.
    /// An empty value disables records and uses temporary subprocess log directories.
    std::string output_root_;

    /// Time from PMIx accepting a spawn request until the child's executor is ready.
    std::chrono::milliseconds subprocess_startup_timeout_{std::chrono::seconds(5)};

    /// Time allowed for subprocess shutdown before forced termination; non-positive
    /// values force immediate termination. Includes the active call and child cleanup.
    std::chrono::milliseconds subprocess_shutdown_grace_period_;

    /**
     * @brief Construct runtime options.
     * @param max_active_tasks_per_job Positive default limit on active tasks per job.
     * @param task_timeout Task-response timeout; terminates only subprocess tasks.
     * @param job_timeout Timeout that fails unfinished tasks and requests unit shutdown.
     * @param output_root Root directory for runtime-managed output folders.
     *                   Empty string (default) disables all file output.
     * @param subprocess_shutdown_grace_period Time allowed for orderly child shutdown.
     * @throws std::invalid_argument if max_active_tasks_per_job is zero.
     */
    RuntimeOptions(std::size_t max_active_tasks_per_job = 1,
                   std::chrono::milliseconds task_timeout = std::chrono::minutes(1),
                   std::chrono::milliseconds job_timeout = std::chrono::minutes(5),
                   std::string output_root = "",
                   std::chrono::milliseconds subprocess_shutdown_grace_period =
                       std::chrono::seconds(5))
        : task_request_timeout_(task_timeout), job_request_timeout_(job_timeout),
          output_root_(std::move(output_root)),
          subprocess_shutdown_grace_period_(subprocess_shutdown_grace_period) {
        set_max_active_tasks_per_job(max_active_tasks_per_job);
    }

  private:
    std::size_t max_active_tasks_per_job_{1};
    std::optional<std::size_t> max_total_active_tasks_;
};

/**
 * @brief Handle for a submitted asynchronous job.
 *
 * Call `get()` to wait for completion and retrieve the final result. It throws
 * `std::runtime_error` when the owning job actor reports a job-level failure.
 */
using JobHandle = std::future<JobRecord>;

/// Final output and elapsed time of one submitted workflow.
struct WorkflowRecord {
    /// Workflow duration from actor startup through controller finalization
    std::chrono::duration<double> run_time_{};

    /// Structured output returned by WorkflowController::finalize(); null by default
    caf::config_value output_;
};

/// Handle for a submitted workflow. get() returns its WorkflowRecord or throws.
using WorkflowHandle = std::future<WorkflowRecord>;

/// A completed job record (which can contain failed tasks) or a job-level exception.
using JobResult = std::variant<JobRecord, std::exception_ptr>;

/// A completed child workflow record or a workflow-level exception.
using WorkflowResult = std::variant<WorkflowRecord, std::exception_ptr>;

/**
 * @brief Policy for submitting jobs and workflows and responding to their completions.
 *
 * The workflow actor calls `initialize()`, `callback()`, and `finalize()` serially.
 * These methods should return promptly so CAF can run other actors. Child results
 * are borrowed for the duration of `callback()`.
 */
class WorkflowController {
  public:
    virtual ~WorkflowController() = default;

    /// Submit the initial children. An empty workflow can finalize immediately.
    virtual void initialize(Workflow&) {}

    /// Respond to a completed child job. The default propagates a job-level exception.
    virtual void callback(Workflow& workflow, WorkflowChildId child_id,
                          const JobResult& result);

    /// Respond to a completed child workflow. The default propagates its exception.
    virtual void callback(Workflow& workflow, WorkflowChildId child_id,
                          const WorkflowResult& result);

    /// Return the result after the last child completes and its callback returns.
    virtual caf::config_value finalize() {
        return {};
    }
};

/**
 * @brief CAF-managed simulation-unit state with an executor retained across tasks.
 *
 * Each SimulationUnit owns its own executor instance, constructed when the actor starts
 * and retained across tasks.
 */
class SimulationUnit {
  public:
    ~SimulationUnit() = default;
    SimulationUnit(SimulationUnit&&) noexcept;
    SimulationUnit& operator=(SimulationUnit&&) noexcept;
    SimulationUnit(const SimulationUnit&) = delete;
    SimulationUnit& operator=(const SimulationUnit&) = delete;

    /// @cond
    SimulationUnit(caf::event_based_actor* self,
                   TaskExecutorRegistry::TaskExecutorFactory factory,
                   const caf::actor& parent_actor, caf::actor process_manager);
    caf::behavior make_behavior();
    /// @endcond

  private:
    TaskExecutorRegistry::TaskExecutorFactory factory_;
    std::unique_ptr<TaskExecutor> task_executor_;
    caf::event_based_actor* self_;
    caf::actor process_manager_;

    // Store an owned snapshot for each completed task. A later call on the same
    // model may overwrite model memory while consumers still need the earlier value.
    std::unordered_map<TaskId, caf::config_value> task_outputs_;

    // The job dispatches at most one task at a time to each unit.
    struct PendingTask {
        TaskId id_;
        Task task_;
        std::vector<std::tuple<std::size_t, TaskId, caf::actor>> inputs_;
        bool collect_;
        caf::typed_response_promise<TaskResult> reply_;
    };
    std::optional<PendingTask> pending_task_;

    void deliver_result(caf::typed_response_promise<TaskResult> reply, TaskResult result);
    void fetch_inputs();
    void missing_output(TaskId producer);
};

/**
 * @brief A move-only job configured before submission and managed by CAF during execution.
 *
 * The job owns its simulation units, tasks, and controller. Task and unit handles
 * remain valid across moves and additions and belong to this job alone.
 */
class Job {
  public:
    Job();
    ~Job();
    Job(Job&&);
    Job& operator=(Job&&);
    Job(const Job&) = delete;
    Job& operator=(const Job&) = delete;

    /// Maximum occupied task slots, including timed-out native calls still running.
    /// An unset limit reads as one before submission and takes the runtime default on
    /// submission.
    std::size_t max_active_tasks() const {
        return max_active_tasks_.value_or(1);
    }

    /// Set this job's limit on occupied task slots.
    /// @throws std::invalid_argument if limit is zero.
    void set_max_active_tasks(std::size_t limit) {
        require_setup();
        if (limit == 0) {
            throw std::invalid_argument("max_active_tasks must be positive");
        }
        max_active_tasks_ = limit;
    }

    /// Prepare a unit under a feature label unique among units accepting new work.
    /// Supply a PMIx rank to pin the unit or omit it for round-robin placement.
    /// @throws std::invalid_argument if the label is empty, contains path separators,
    /// or duplicates a label of a unit accepting work.
    UnitHandle add_unit(std::string feature_id, TaskExecutorId executor_id,
                        std::optional<ProcessRank> rank = std::nullopt);

    /// Call from JobController::initialize() or JobController::callback() to close the
    /// unit to new tasks and new references to its outputs. Destroy it after its
    /// accepted tasks and their accepted output consumers have finished or failed.
    void remove_unit(const UnitHandle& unit);

    /// Append a task before submission or during initialize() or callback().
    /// Prerequisites must already be added to this job but need not have finished.
    /// Each output reference adds its producer as a prerequisite.
    /// Dispatch waits until all prerequisites succeed.
    /// Ready tasks may overtake blocked tasks on the same unit; ordering requires
    /// dependencies. Each unit executes at most one task at a time.
    /// @throws std::invalid_argument if a dependency is not an earlier task in this job.
    TaskHandle add_task(Task task);

    /// Borrow a task definition; additions may invalidate this reference
    const Task& task(const TaskHandle& handle) const;

    /// Borrow the completion record. An empty optional means the task is unfinished.
    /// Adding tasks may invalidate this reference.
    const std::optional<TaskRecord>& record(const TaskHandle& handle) const;

    /// Borrow a collected output until release. An unfinished, uncollected, released,
    /// or explicitly null output reads as null.
    /// @throws std::invalid_argument if the handle has expired or belongs to another job.
    const caf::config_value& output(const TaskHandle& handle) const;

    /// Release a completed task's arguments, dependencies, output references, and
    /// collected value. Call from JobController::callback() once the task has a
    /// completion record. Repeated release is harmless.
    /// Queued consumers that need the output fail. Once the job removes a consumer
    /// from the queue and reserves its slot, the consumer retains access until it
    /// finishes or fails, even if its unit or peer connection is still being created.
    /// New references to the output are rejected. Completion-only dependencies remain
    /// valid because the record, timing, and task identity survive release.
    void release_task_data(const TaskHandle& handle);

    /// Return event offsets by value, including -1 for events that have not occurred
    TaskTiming timing(const TaskHandle& handle) const;

    /// Borrow a unit label, including after removal; unit additions may invalidate it
    const std::string& unit_label(const UnitHandle& unit) const;

    /// Append an operation using the Task argument constructors
    /// Prerequisites follow the same submission and success rules as add_task(Task).
    template <class... Args> TaskHandle add_task(const UnitHandle& unit, Args&&... args) {
        return add_task(Task{unit, std::forward<Args>(args)...});
    }

    /// Report a job-level error from initialize() or callback().
    void fail(std::string reason);

    /// Construct and own a controller before submission, forwarding its arguments.
    /// For example, `job.set_controller<miaow::SingleTaskPerUnitController>()`.
    template <class Controller, class... Args>
        requires std::derived_from<Controller, JobController> &&
                 std::constructible_from<Controller, Args...>
    void set_controller(Args&&... args) {
        require_setup();
        job_controller_ = std::make_unique<Controller>(std::forward<Args>(args)...);
    }

    /// Transfer controller ownership to the job before submission
    void set_controller(std::unique_ptr<JobController> controller);

    /// @cond
    // CAF supplies actor context while adopting the prepared job state
    Job(caf::event_based_actor* self, std::string run_directory, JobId job_id,
        std::shared_ptr<Job> job, RuntimeOptions runtime_options,
        caf::actor orchestrator_actor, caf::actor process_manager, bool multiple_processes);
    caf::behavior make_behavior();
    /// @endcond

  private:
    void require_setup() const;
    void require_access() const;
    void prepare_submission();
    void release_task_data_by_id(TaskId task_id);
    void shutdown_units();
    void shutdown_unit(std::size_t unit_index, std::string failure = {});
    void prepare_tasks(std::size_t first_task_index);
    void complete_job();
    void finish_job();
    void begin_job_error_shutdown(std::string error_message);
    void advance();
    void fail_unit(std::size_t unit_index, std::string reason);
    void unit_terminated(std::size_t unit_index, const caf::error& reason);
    void record_task(std::size_t task_index, TaskResult task_result);
    void release_producer_output(TaskId producer);
    bool record_dependency_failure(std::size_t task_index);
    void process_deferred_releases();
    void complete_task(std::size_t unit_index, std::size_t task_index,
                       TaskResult task_result,
                       std::optional<std::size_t> new_program_id = std::nullopt);
    void return_task_slot();
    void dispatch_tasks();
    void prepare_inputs(std::size_t task_index);
    void send_task(std::size_t task_index);
    void write_job_record(const JobRecord& record) const;

    caf::event_based_actor* self_{nullptr};

    // Resolved run directory for records and diagnostics; empty disables file output
    std::string run_directory_;

    // Runtime-assigned submission identifier copied into the final job record
    JobId job_id_{0};

    // Runtime options for this job, copied from the runtime config
    RuntimeOptions runtime_options_;

    // A job without an explicit limit inherits the runtime default at submission
    std::optional<std::size_t> max_active_tasks_;

    // Controller configured before submission and retained for this job
    // The task generation policy determines when the job actor calls callback()
    // The controller appends tasks through this job and stays in the parent process
    std::unique_ptr<JobController> job_controller_{std::make_unique<JobController>()};

    caf::actor process_manager_;
    bool multiple_processes_{false};

    enum class UnitState { accepting_tasks, removal_requested, reaping, stopping, failed };

    struct UnitBinding {
        std::string feature_id_;
        TaskExecutorId task_executor_id_;
        std::optional<ProcessRank> process_rank_;
        caf::actor simulation_unit_actor_;
        std::optional<std::size_t> active_task_index_;
        UnitState state_{UnitState::accepting_tasks};
        caf::disposable deadline_;

        // Retain instruction identities independently of task output lifetimes.
        std::unordered_map<std::shared_ptr<const std::vector<BmiInstruction>>, std::size_t>
            program_ids_{};

        std::optional<std::size_t> prepare_program(Task& task) const;
    };

    // Bindings retain identity after execution resources are released
    std::vector<UnitBinding> units_;

    // Shared identity and task storage survive the move to the job actor.
    std::shared_ptr<core::TaskGraph> graph_;

    // Only explicitly requested outputs travel back to the job.
    std::unordered_map<TaskId, caf::config_value> collected_outputs_;

    // Parent-only release flags distinguish discarded outputs from legitimate null values
    std::vector<bool> task_data_released_;

    // Each accepted argument referring to a producer keeps that output available until
    // its consumer is terminal. Completion-only dependencies never need the value.
    std::unordered_map<TaskId, std::size_t> unfinished_output_references_;

    // Completed tasks awaiting delivery to the controller.
    std::vector<TaskHandle> completed_tasks_;

    // Submission order prioritizes ready tasks; blocked tasks and busy targets are skipped
    std::deque<std::size_t> pending_task_indices_;

    // Occupied task slots; timed-out native calls hold their slot until actor termination
    std::size_t active_task_count_{0};

    // Handle to the orchestrator that spawned this job.
    caf::actor orchestrator_actor_;

    // At most one request awaits a grant, even when multiple tasks are running.
    bool task_slot_requested_{false};

    // The received grant is available until one task uses it or the job returns it.
    bool task_slot_granted_{false};

    std::vector<UnitFailure> pending_unit_failures_;

    // Failed results or released outputs may invalidate queued tasks
    bool needs_dependency_failure_check_{false};

    // Final delivery waits until every activated unit has terminated
    bool finishing_{false};
    std::optional<std::string> pending_error_message_;

    // Response promise used to deliver the final JobRecord or a job-level error
    std::optional<caf::typed_response_promise<JobRecord>> response_promise_;

    // Delayed message that tells the job actor when its configured timeout expires
    caf::disposable job_timeout_;

    // Wall-clock start time for the full job
    std::chrono::steady_clock::time_point job_start_time_;

    friend class Runtime;
    friend class Workflow;
};

/**
 * @brief CAF-managed scope that submits children on the same runtime.
 *
 * Controllers use the Workflow passed to initialize() and callback(). Each submit
 * call returns a WorkflowChildId identifying a direct child job or workflow within
 * this parent workflow. The callback receives that ID on completion.
 */
class Workflow {
  public:
    /// Submit a job with independent units and a runtime-wide JobId in its record.
    WorkflowChildId submit(Job& job);
    WorkflowChildId submit(Job&& job) {
        return submit(job);
    }

    /// Submit a child workflow with its own controller and local child IDs.
    WorkflowChildId submit(std::unique_ptr<WorkflowController>&& controller);
    template <std::derived_from<WorkflowController> Controller>
    WorkflowChildId submit(std::unique_ptr<Controller>& controller) {
        return submit(std::move(controller));
    }

    /// @cond
    Workflow(caf::event_based_actor* self, caf::actor orchestrator_actor,
             std::unique_ptr<WorkflowController> controller);
    caf::behavior make_behavior();
    /// @endcond

  private:
    template <class Value, class Submission>
    WorkflowChildId submit_child(std::shared_ptr<Submission> submission);
    template <class Hook> void run_hook(Hook hook);
    template <class Result>
    void complete_child(WorkflowChildId child_id, const Result& result);
    void finish_if_idle();

    caf::event_based_actor* self_;
    caf::actor orchestrator_actor_;
    std::unique_ptr<WorkflowController> controller_;

    // Each asynchronous CAF request carries its own child ID in the continuation.
    WorkflowChildId next_child_id_{0};
    std::size_t pending_children_{0};
    bool accepting_children_{false};

    // A failed controller drains accepted children before reporting its error.
    std::exception_ptr controller_error_;
    std::optional<caf::typed_response_promise<WorkflowRecord>> response_promise_;

    // Monotonic origin for elapsed workflow time through controller finalization
    std::chrono::steady_clock::time_point workflow_start_time_;
};

/**
 * @brief Serialize or deserialize a `Task` for CAF actor messaging.
 * @tparam Inspector CAF inspector type.
 * @param inspector Inspector driving serialization or deserialization.
 * @param task `Task` payload to inspect.
 * @return true when all fields were inspected successfully.
 */
template <class Inspector> bool inspect(Inspector& inspector, Task& task) {
    // Output references and collection requests travel separately with dispatch.
    return inspector.object(task).fields(
        inspector.field("operation", task.operation_).fallback(std::string{}),
        inspector.field("unit_id", task.unit_id_), inspector.field("args", task.args_),
        inspector.field("program", task.program_),
        inspector.field("program_id", task.program_id_),
        inspector.field("task_output_dir", task.task_output_dir_));
}

/**
 * @brief Serialize or deserialize a `TaskStatus` for CAF actor messaging.
 * @tparam Inspector CAF inspector type.
 * @param inspector Inspector driving serialization or deserialization.
 * @param task_status `TaskStatus` payload to inspect.
 * @return true when the status value was inspected successfully.
 */
template <class Inspector> bool inspect(Inspector& inspector, TaskStatus& task_status) {
    // Task status uses "succeeded" or "failed" in actor messages and JSON
    std::string status_value = task_status_to_string(task_status);
    const bool inspected = inspector.apply(status_value);
    if (!inspected) {
        return false;
    }
    task_status = status_value == "succeeded" ? TaskStatus::succeeded : TaskStatus::failed;
    return true;
}

/// Completion metadata is serialized independently of any collected model values.
template <class Inspector> bool inspect(Inspector& inspector, TaskRecord& record) {
    return inspector.object(record).fields(inspector.field("status", record.status_),
                                           inspector.field("message", record.message_),
                                           inspector.field("artifact_paths",
                                                           record.artifact_paths_));
}

/**
 * @brief Serialize or deserialize a `TaskResult` for CAF actor messaging.
 * @tparam Inspector CAF inspector type.
 * @param inspector Inspector driving serialization or deserialization.
 * @param task_result `TaskResult` payload to inspect.
 * @return true when all fields were inspected successfully.
 */
template <class Inspector> bool inspect(Inspector& inspector, TaskResult& task_result) {
    // Defines how CAF serializes/deserializes `TaskResult` for actor messaging
    return inspector.object(task_result)
        .fields(
            inspector.field("status", task_result.record_.status_),
            inspector.field("message", task_result.record_.message_),
            inspector.field("output", task_result.output_).fallback(caf::config_value{}),
            inspector.field("artifact_paths", task_result.record_.artifact_paths_));
}

/**
 * @brief Serialize or deserialize task timing offsets for CAF actor messaging.
 * @tparam Inspector CAF inspector type.
 * @param inspector Inspector driving serialization or deserialization.
 * @param timing Event offsets to inspect.
 * @return true when all fields were inspected successfully.
 */
template <class Inspector> bool inspect(Inspector& inspector, TaskTiming& timing) {
    return inspector.object(timing).fields(
        inspector.field("dispatch_offset_ns", timing.dispatch_offset_ns_),
        inspector.field("completion_offset_ns", timing.completion_offset_ns_),
        inspector.field("execution_start_offset_ns", timing.execution_start_offset_ns_),
        inspector.field("execution_end_offset_ns", timing.execution_end_offset_ns_));
}

/**
 * @brief Serialize or deserialize a `JobRecord` for CAF actor messaging.
 * @tparam Inspector CAF inspector type.
 * @param inspector Inspector driving serialization or deserialization.
 * @param job_record `JobRecord` payload to inspect.
 * @return true when all fields were inspected successfully.
 */
template <class Inspector> bool inspect(Inspector& inspector, JobRecord& job_record) {
    // Defines how CAF serializes/deserializes `JobRecord` for actor messaging
    return inspector.object(job_record)
        .fields(
            inspector.field("job_id", job_record.job_id_),
            inspector.field("miaow_version", job_record.miaow_version_)
                .fallback(std::string{}),
            inspector.field("task_records", job_record.task_records_),
            inspector.field("task_timings", job_record.task_timings_),
            inspector.field("run_time", job_record.run_time_),
            inspector.field("output", job_record.output_).fallback(caf::config_value{}));
}

/// Serialize or deserialize workflow output and elapsed time for CAF actor messaging.
template <class Inspector> bool inspect(Inspector& inspector, WorkflowRecord& record) {
    return inspector.object(record).fields(inspector.field("run_time", record.run_time_),
                                           inspector.field("output", record.output_));
}

/**
 * @brief Actor runtime for orchestrating simulation `Task`s.
 *
 * The runtime is model-agnostic and thread-safe.
 * In a PMIx launch, each process constructs its own Runtime with the same executor
 * registrations. Rank zero submits jobs and workflows. Other ranks call
 * wait_for_shutdown() after construction.
 * Each job manages its simulation units. Each SimulationUnit owns its executor and
 * output snapshots. The controller handles unavailable units; its default
 * policy fails the job.
 */
class Runtime {
  public:
    /**
     * @brief Construct `Runtime` from a registry with default options.
     * @param task_executor_registry Registry mapping `task_executor_id` to factory.
     * @throws std::invalid_argument if `task_executor_registry` is empty.
     */
    Runtime(const TaskExecutorRegistry& task_executor_registry);

    /**
     * @brief Construct `Runtime` from a registry and options.
     * @param task_executor_registry Registry mapping `task_executor_id` to factory.
     * @param options `Runtime` scheduling and timeout options.
     * @throws std::invalid_argument if `task_executor_registry` is empty.
     */
    Runtime(const TaskExecutorRegistry& task_executor_registry, RuntimeOptions options);

    /// Request actor shutdown before releasing the shared CAF actor system
    ~Runtime();

    /// PMIx rank of this process, or zero for local execution.
    ProcessRank rank() const;

    /// Number of processes in this run, including the coordinator and excluding
    /// subprocesses.
    std::size_t process_count() const;

    /// Rank zero owns the orchestrator and accepts application submissions.
    bool is_coordinator() const;

    /// Wait for the local process manager to stop and return the process exit status.
    int wait_for_shutdown() const;

    /**
     * @brief Submit a configured job for asynchronous unit execution.
     *
     * JobController::initialize(Job&) runs once before dispatch and may add work
     * alongside caller-provided tasks. Controller errors propagate through
     * JobHandle::get().
     * @param job Job whose units, tasks, and controller are transferred to the runtime.
     * @return Handle for retrieving the completed job record.
     * @throws std::invalid_argument if the controller is null.
     */
    JobHandle submit(Job& job) const;
    JobHandle submit(Job&& job) const {
        return submit(job);
    }

    /// Consume a workflow controller and return a future for its output and elapsed time.
    /// @throws std::invalid_argument if controller is null.
    WorkflowHandle submit(std::unique_ptr<WorkflowController>&& controller) const;
    template <std::derived_from<WorkflowController> Controller>
    WorkflowHandle submit(std::unique_ptr<Controller>& controller) const {
        return submit(std::move(controller));
    }

    /// Absolute run directory on the coordinator, or empty when output is disabled
    /// or this process is not the coordinator.
    const std::string& run_directory() const {
        return run_directory_;
    }

  private:
    friend int run_subprocess_worker(int, char*[], const TaskExecutorRegistry&,
                                     TaskExecutorId);
    Runtime(const TaskExecutorRegistry&, RuntimeOptions, std::uint16_t parent_port,
            std::uint64_t launch_id, TaskExecutorId executor);
    void start_actor_system(std::uint16_t parent_port, TaskExecutorId executor);
    void connect(std::uint16_t parent_port, TaskExecutorId executor);
    caf::actor process_manager_actor_;

    // Application promises for root jobs submitted through Runtime::submit()
    using PendingJobs = std::unordered_map<JobId, std::promise<JobRecord>>;

    // Application promises for root workflows submitted through Runtime::submit()
    using PendingWorkflows =
        std::unordered_map<core::WorkflowRequestId, std::promise<WorkflowRecord>>;

    // Shared task executor registry used by all `simulation_unit_actor`s in this runtime
    std::shared_ptr<const TaskExecutorRegistry> task_executor_registry_;

    // Runtime options copied into each job actor's Job
    RuntimeOptions runtime_options_;

    // Unique output directory allocated for this runtime when file output is enabled
    std::string run_directory_;

    // Monotonic job ID counter shared by root jobs and workflow child jobs
    mutable std::atomic<JobId> next_job_id_{0};

    // Monotonic counter for root workflow requests, independent of actor and child IDs
    mutable std::atomic<core::WorkflowRequestId> next_workflow_request_id_{0};

    // Protect both maps of application promises for root submissions
    mutable std::mutex pending_results_mutex_;

    // Pending root job promises, including submissions queued before actor creation
    mutable PendingJobs pending_jobs_;

    // Pending root workflow promises, including submissions queued before actor creation
    mutable PendingWorkflows pending_workflows_;

    // Finalize PMIx after the CAF actor system has stopped.
    std::unique_ptr<core::PmixSession> session_;

    // Launch ID of the current process. The coordinator process and all other
    // processes started in the initial application launch (e.g., by Slurm or
    // PRRTE) use zero. Subprocesses launched by MIAOW receive a nonzero ID.
    std::uint64_t process_launch_id_;

    // CAF actor system configuration for this runtime instance
    std::shared_ptr<caf::actor_system_config> actor_system_config_;

    // CAF actor system for this runtime instance
    std::shared_ptr<caf::actor_system> actor_system_;

    // Top-level actor that launches jobs and workflows and routes results to their
    // submitters.
    caf::actor orchestrator_actor_;
};

} // namespace miaow

// Register the public types carried by MIAOW actor messages
CAF_BEGIN_TYPE_ID_BLOCK(miaow_module, caf::first_custom_type_id)
CAF_ADD_TYPE_ID(miaow_module, (miaow::BmiInput))
CAF_ADD_TYPE_ID(miaow_module, (miaow::BmiSetValue))
CAF_ADD_TYPE_ID(miaow_module, (miaow::BmiUpdate))
CAF_ADD_TYPE_ID(miaow_module, (miaow::BmiGetValue))
CAF_ADD_TYPE_ID(miaow_module, (miaow::BmiGetValueAtIndices))
CAF_ADD_TYPE_ID(miaow_module, (miaow::BmiSetValueAtIndices))
CAF_ADD_TYPE_ID(miaow_module, (std::vector<int>))
CAF_ADD_TYPE_ID(miaow_module, (miaow::Task))
CAF_ADD_TYPE_ID(miaow_module, (miaow::TaskResult))
CAF_ADD_TYPE_ID(miaow_module, (miaow::TaskTiming))
CAF_ADD_TYPE_ID(miaow_module, (std::vector<miaow::TaskTiming>))
CAF_ADD_TYPE_ID(miaow_module, (std::vector<std::optional<miaow::TaskRecord>>))
CAF_ADD_TYPE_ID(miaow_module, (std::vector<miaow::Task>))
CAF_ADD_TYPE_ID(miaow_module, (miaow::JobRecord))
CAF_ADD_TYPE_ID(miaow_module, (miaow::WorkflowRecord))
CAF_END_TYPE_ID_BLOCK(miaow_module)
