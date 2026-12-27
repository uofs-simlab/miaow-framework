#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <future>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <caf/all.hpp>
#include <caf/ipv4_address.hpp>
#include <caf/ipv4_endpoint.hpp>
#include <caf/ipv4_subnet.hpp>
#include <caf/ipv6_address.hpp>
#include <caf/ipv6_endpoint.hpp>
#include <caf/ipv6_subnet.hpp>
#include <caf/io/middleman.hpp>
#include <caf/type_id.hpp>

#include "pmix.hpp"
#include "internal.hpp"

namespace miaow {

static std::once_flag caf_init_flag;

static std::filesystem::path run_directory_path(const RuntimeOptions& runtime_options,
                                                std::uint64_t run_id) {
    return std::filesystem::path(runtime_options.output_root_) /
           ("run_" + std::to_string(run_id));
}

static std::optional<std::uint64_t>
parse_run_directory_id(const std::string& directory_name) {
    constexpr const char* run_prefix = "run_";
    constexpr std::size_t run_prefix_size = 4;
    if (!directory_name.starts_with(run_prefix) ||
        directory_name.size() == run_prefix_size) {
        return std::nullopt;
    }

    std::uint64_t run_id = 0;
    const char* run_id_begin = directory_name.data() + run_prefix_size;
    const char* run_id_end = directory_name.data() + directory_name.size();
    const std::from_chars_result result = std::from_chars(run_id_begin, run_id_end, run_id);
    if (result.ec != std::errc() || result.ptr != run_id_end) {
        return std::nullopt;
    }
    return run_id;
}

// Claim an unused run directory without overwriting output from earlier runtimes
static std::string allocate_run_directory(const RuntimeOptions& runtime_options) {
    if (runtime_options.output_root_.empty()) {
        return {};
    }

    const std::filesystem::path output_root(runtime_options.output_root_);
    std::filesystem::create_directories(output_root);

    std::uint64_t max_run_id = 0;
    bool found_run_id = false;
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(output_root)) {
        const std::optional<std::uint64_t> run_id =
            parse_run_directory_id(entry.path().filename().string());
        if (!run_id.has_value()) {
            continue;
        }
        max_run_id = found_run_id ? std::max(max_run_id, *run_id) : *run_id;
        found_run_id = true;
    }

    // Claim the run directory in case another runtime creates one first
    std::uint64_t run_id = found_run_id ? max_run_id + 1 : 0;
    while (
        !std::filesystem::create_directory(run_directory_path(runtime_options, run_id))) {
        ++run_id;
    }
    return std::filesystem::absolute(run_directory_path(runtime_options, run_id)).string();
}

// Initialize CAF global meta objects exactly once in a thread-safe way
static void initialize_caf_once() {
    std::call_once(caf_init_flag, [] {
        caf::core::init_global_meta_objects();
        caf::init_global_meta_objects<caf::id_block::miaow_module>();
        caf::init_global_meta_objects<caf::id_block::miaow_internal_module>();
        caf::io::middleman::init_global_meta_objects();
    });
}

// Construct a Runtime with default runtime options
Runtime::Runtime(const TaskExecutorRegistry& task_executor_registry)
    : Runtime(task_executor_registry, RuntimeOptions{}) {}

// Each process owns a CAF actor system. Only the coordinator creates an orchestrator.
Runtime::Runtime(const TaskExecutorRegistry& task_executor_registry, RuntimeOptions options)
    : Runtime(task_executor_registry, std::move(options), /*parent_port=*/0,
              /*launch_id=*/0, /*executor=*/0) {}

Runtime::Runtime(const TaskExecutorRegistry& task_executor_registry, RuntimeOptions options,
                 std::uint16_t parent_port, std::uint64_t launch_id,
                 TaskExecutorId executor)
    : task_executor_registry_(
          std::make_shared<const TaskExecutorRegistry>(task_executor_registry)),
      runtime_options_(std::move(options)), process_launch_id_(launch_id) {
    // initialize CAF global meta objects exactly once in a thread-safe way
    initialize_caf_once();
    session_ = std::make_unique<core::PmixSession>();
    start_actor_system(parent_port, executor);
}

void Runtime::start_actor_system(std::uint16_t parent_port, TaskExecutorId executor) try {
    // Require registered task executors before starting the runtime
    if (task_executor_registry_->empty()) {
        throw std::invalid_argument("Runtime requires at least one TaskExecutor");
    }
    if (runtime_options_.caf_scheduler_threads_ == 0) {
        throw std::invalid_argument("caf_scheduler_threads must be positive");
    }
    if (runtime_options_.caf_scheduler_policy_ &&
        !core::is_scheduler_policy(*runtime_options_.caf_scheduler_policy_)) {
        throw std::invalid_argument("caf_scheduler_policy must be sharing or stealing");
    }

    if (is_coordinator()) {
        run_directory_ = allocate_run_directory(runtime_options_);
    }

    actor_system_config_ = std::make_shared<caf::actor_system_config>();
    if (runtime_options_.caf_scheduler_threads_) {
        actor_system_config_->set("caf.scheduler.max-threads",
                                  *runtime_options_.caf_scheduler_threads_);
    }
    if (runtime_options_.caf_scheduler_policy_) {
        actor_system_config_->set("caf.scheduler.policy",
                                  *runtime_options_.caf_scheduler_policy_);
    }
    const bool needs_subprocess_listener =
        !process_launch_id_ && task_executor_registry_->has_subprocess_executor();
    if (process_launch_id_ || needs_subprocess_listener || process_count() > 1) {
        actor_system_config_->load<caf::io::middleman>();
    }
    actor_system_ = std::make_shared<caf::actor_system>(*actor_system_config_);

    // The manager outlives the jobs counted by await_all_actors_done().
    process_manager_actor_ = actor_system_->spawn<caf::hidden>(
        caf::actor_from_state<core::ProcessManager>, session_.get(),
        task_executor_registry_, runtime_options_.subprocess_startup_timeout_,
        runtime_options_.subprocess_shutdown_grace_period_, process_launch_id_);
    if (needs_subprocess_listener) {
        session_->watch_children(process_manager_actor_);
        const auto port =
            actor_system_->middleman().publish(process_manager_actor_, 0,
                                               core::subprocess_registration_host);
        if (!port) {
            throw std::runtime_error("failed to publish process manager: " +
                                     caf::to_string(port.error()));
        }
        // Queue the listener port before registration or any job can request a unit.
        caf::anon_mail(caf::put_atom_v, *port).send(process_manager_actor_);
    }

    if (process_count() > 1 || process_launch_id_) {
        connect(parent_port, executor);
        if (!is_coordinator()) {
            return;
        }
    }

    // Spawn the shared orchestrator for job and workflow submission and completion
    orchestrator_actor_ =
        actor_system_->spawn(caf::actor_from_state<core::Orchestrator>, runtime_options_,
                             run_directory_, process_manager_actor_, process_count() > 1,
                             &next_job_id_, &pending_results_mutex_, &pending_jobs_,
                             &pending_workflows_);
} catch (const std::exception& exception) {
    // Publishing a listener or registering with a peer can fail after the manager starts.
    if (process_manager_actor_) {
        caf::scoped_actor self{*actor_system_};
        caf::anon_send_exit(process_manager_actor_, caf::exit_reason::user_shutdown);
        self->wait_for(process_manager_actor_);
    }
    session_->stop_watching();
    // Peers may be waiting in the PMIx collective even before CAF registration.
    if (process_count() > 1) {
        core::PmixSession::abort(exception.what());
    }
    throw;
}

// Request actor shutdown before releasing the shared actor system
Runtime::~Runtime() {
    // Take all outstanding application promises before requesting actor shutdown
    PendingJobs pending_jobs;
    PendingWorkflows pending_workflows;
    {
        std::lock_guard<std::mutex> lock(pending_results_mutex_);
        pending_jobs.swap(pending_jobs_);
        pending_workflows.swap(pending_workflows_);
    }
    for (auto& [job_id, promise] : pending_jobs) {
        promise.set_exception(
            std::make_exception_ptr(std::runtime_error("Runtime shutdown")));
    }
    for (auto& [request_id, promise] : pending_workflows) {
        promise.set_exception(
            std::make_exception_ptr(std::runtime_error("Runtime shutdown")));
    }

    if (orchestrator_actor_) {
        // Runtime -> orchestrator_actor: stop workflows and jobs
        caf::anon_mail(core::shutdown_atom_v).urgent().send(orchestrator_actor_);
    }

    // Wait for unit cleanup before removing the empty diagnostic root
    orchestrator_actor_ = caf::actor{};
    if (is_coordinator()) {
        actor_system_->await_all_actors_done();
        caf::anon_mail(caf::close_atom_v).send(process_manager_actor_);
    }
    {
        caf::scoped_actor self{*actor_system_};
        self->wait_for(process_manager_actor_);
    }
    session_->stop_watching();
    process_manager_actor_ = {};
    actor_system_.reset();
    if (!run_directory_.empty()) {
        std::error_code ignored_error;
        std::filesystem::remove(std::filesystem::path(run_directory_) / "logs",
                                ignored_error);
    }
}

ProcessRank Runtime::rank() const {
    return session_->rank_;
}

std::size_t Runtime::process_count() const {
    return session_->process_count_;
}

bool Runtime::is_coordinator() const {
    return !process_launch_id_ && rank() == 0;
}

int Runtime::wait_for_shutdown() const {
    if (is_coordinator()) {
        throw std::logic_error("the coordinator cannot wait for shutdown");
    }
    caf::scoped_actor self{*actor_system_};
    self->monitor(process_manager_actor_);
    int status = 0;
    self->receive([&](const caf::down_msg& message) { status = message.reason ? 1 : 0; });
    return status;
}

Job::Job() : graph_(std::make_shared<core::TaskGraph>()) {}
Job::~Job() = default;
Job::Job(Job&&) = default;
Job& Job::operator=(Job&&) = default;

void JobController::callback(Job& job, std::span<const TaskHandle>,
                             std::span<const UnitFailure> failed_units) {
    // If any units failed, mark the job as failed and return immediately
    if (!failed_units.empty()) {
        job.fail(failed_units.front().reason_);
    }
}

void SingleTaskPerUnitController::callback(Job& job,
                                           std::span<const TaskHandle> completed_tasks,
                                           std::span<const UnitFailure> failed_units) {
    if (!failed_units.empty()) {
        job.fail(failed_units.front().reason_);
        return;
    }

    for (const TaskHandle& task : completed_tasks) {
        job.remove_unit(task.unit());
    }
}

void Job::require_setup() const {
    if (!graph_ || graph_->submitted_) {
        throw std::logic_error("job setup has ended");
    }
}

void Job::require_access() const {
    if (!graph_) {
        throw std::logic_error("job has been moved or submitted");
    }
    graph_->require_access();
}

TaskId TaskHandle::id_for(const std::weak_ptr<core::TaskGraph>& owner) const {
    if (unit_.owner_.expired() || unit_.owner_.owner_before(owner) ||
        owner.owner_before(unit_.owner_)) {
        throw std::invalid_argument("task handle must belong to this job");
    }
    return id_;
}

std::shared_ptr<core::TaskGraph> TaskHandle::graph() const {
    auto graph = unit_.owner_.lock();
    if (!graph) {
        throw std::logic_error("task handle has expired");
    }
    graph->require_access();
    return graph;
}

TaskHandle Job::add_task(Task task) {
    require_access();
    if (task.owner_.lock() != graph_) {
        throw std::invalid_argument("task target must belong to this job");
    }
    if (task.unit_id_ >= units_.size()) {
        throw std::invalid_argument("task target must be an existing unit in this job");
    }
    if (units_[task.unit_id_].state_ != UnitState::accepting_tasks || finishing_) {
        throw std::invalid_argument("task target is no longer accepting work");
    }

    // Include output producers in the prerequisites before validating their task IDs
    for (const auto& reference : task.output_references_) {
        const TaskId producer = reference.second;
        if (std::find(task.dependencies_.begin(), task.dependencies_.end(), producer) ==
            task.dependencies_.end()) {
            task.dependencies_.push_back(producer);
        }
    }
    const TaskId task_id = static_cast<TaskId>(graph_->tasks_.size());
    for (TaskId dependency : task.dependencies_) {
        if (dependency >= task_id) {
            throw std::invalid_argument("cannot add task " + std::to_string(task_id) +
                                        " (" + units_[task.unit_id_].feature_id_ + ", " +
                                        task.operation_ + "): prerequisite " +
                                        std::to_string(dependency) +
                                        " must be an earlier task in this job");
        }
    }
    for (const auto& [argument_index, producer] : task.output_references_) {
        if (argument_index >= task.args_.size()) {
            throw std::invalid_argument("task output reference must name an argument");
        }
        if (units_[graph_->tasks_[producer].unit_id_].state_ !=
            UnitState::accepting_tasks) {
            throw std::invalid_argument(
                "task output reference names a closed producer unit");
        }
        if (task_data_released_[producer]) {
            throw std::invalid_argument("task output reference names released data");
        }
    }
    // Resolve relative paths here so placement cannot change the artifact destination.
    if (!task.task_output_dir_.empty()) {
        task.task_output_dir_ = std::filesystem::absolute(task.task_output_dir_).string();
    }
    graph_->tasks_.push_back(std::move(task));
    graph_->task_records_.emplace_back();
    task_data_released_.push_back(false);
    graph_->task_timings_.emplace_back();

    // Include accepted inputs before controller-added tasks are prepared for dispatch
    for (const auto& reference : graph_->tasks_.back().output_references_) {
        ++unfinished_output_references_[reference.second];
    }
    return TaskHandle{UnitHandle{graph_, graph_->tasks_.back().unit_id_}, task_id};
}

const Task& Job::task(const TaskHandle& handle) const {
    const TaskId task_id = handle.id_for(graph_);
    return graph_->tasks_.at(task_id);
}

const std::optional<TaskRecord>& Job::record(const TaskHandle& handle) const {
    const TaskId task_id = handle.id_for(graph_);
    return graph_->task_records_.at(task_id);
}

void TaskHandle::request_output() const {
    const auto owner = graph();
    Task& task = owner->tasks_.at(id_);
    if (owner->task_timings_[id_].dispatch_offset_ns_ >= 0 || owner->task_records_[id_]) {
        throw std::logic_error("request_output must precede dispatch");
    }
    task.deliver_output_to_job_ = true;
}

const caf::config_value& Job::output(const TaskHandle& handle) const {
    const TaskId task_id = handle.id_for(graph_);
    static const caf::config_value empty;
    // Check the ID separately because a valid task can have no collected output.
    (void)graph_->tasks_.at(task_id);
    const auto found = collected_outputs_.find(task_id);
    return found == collected_outputs_.end() ? empty : found->second;
}

void Job::release_task_data(const TaskHandle& handle) {
    require_access();
    release_task_data_by_id(handle.id_for(graph_));
}

void Job::release_task_data_by_id(TaskId task_id) {
    if (!self_) {
        throw std::logic_error("Job::release_task_data requires a running controller hook");
    }
    std::optional<TaskRecord>& result = graph_->task_records_.at(task_id);
    if (!result) {
        throw std::logic_error("task data can only be released after completion");
    }

    // Keep the result present so completion and success dependencies still work
    Task& task = graph_->tasks_[task_id];
    std::vector<caf::config_value>{}.swap(task.args_);
    task.program_.reset();
    std::vector<TaskId>{}.swap(task.dependencies_);
    task.output_references_.clear();
    collected_outputs_.erase(task_id);
    task_data_released_[task_id] = true;

    // Queued consumers fail on the next scheduling pass. Consumers with a reserved
    // slot may still need the snapshot while their unit or connection is being created.
    if (unfinished_output_references_.contains(task_id)) {
        needs_dependency_failure_check_ = true;
    } else {
        release_producer_output(task_id);
    }
}

void TaskHandle::release_after(const TaskHandle& consumer) const {
    const auto owner = graph();
    owner->deferred_releases_.emplace_back(id_, std::vector<TaskId>{
                                                    consumer.id_for(unit_.owner_)});
}

void TaskHandle::release_after(const std::vector<TaskHandle>& consumers) const {
    const auto owner = graph();
    std::vector<TaskId> ids;
    ids.reserve(consumers.size());
    for (const TaskHandle& consumer : consumers) {
        ids.push_back(consumer.id_for(unit_.owner_));
    }
    owner->deferred_releases_.emplace_back(id_, std::move(ids));
}

void TaskHandle::release_on_completion() const {
    graph()->deferred_releases_.emplace_back(id_, std::vector<TaskId>{});
}

TaskTiming Job::timing(const TaskHandle& handle) const {
    const TaskId task_id = handle.id_for(graph_);
    return graph_->task_timings_.at(task_id);
}

const std::string& Job::unit_label(const UnitHandle& unit) const {
    if (!graph_ || unit.owner_.lock() != graph_) {
        throw std::invalid_argument("unit handle must belong to this job");
    }
    const SimulationUnitId unit_id = unit.id_;
    if (unit_id >= units_.size()) {
        throw std::invalid_argument("unit ID must name an existing unit in this job");
    }
    return units_[unit_id].feature_id_;
}

void Job::remove_unit(const UnitHandle& handle) {
    require_access();
    if (handle.owner_.lock() != graph_) {
        throw std::invalid_argument("unit handle must belong to this job");
    }
    const SimulationUnitId unit_id = handle.id_;
    if (!self_) {
        throw std::logic_error("Job::remove_unit requires a running controller hook");
    }
    if (unit_id >= units_.size()) {
        throw std::invalid_argument("unit ID must name an existing unit in this job");
    }
    UnitBinding& unit = units_[unit_id];
    if (unit.state_ == UnitState::accepting_tasks) {
        unit.state_ = UnitState::removal_requested;
    } else if (unit.state_ == UnitState::failed) {
        shutdown_unit(unit_id);
    }
}

void Job::set_controller(std::unique_ptr<JobController> controller) {
    require_setup();
    job_controller_ = std::move(controller);
}

// Prepare unit state without constructing an executor or starting an actor
UnitHandle Job::add_unit(std::string feature_id, TaskExecutorId executor_id,
                         std::optional<ProcessRank> rank) {
    require_access();
    if (feature_id.empty()) {
        throw std::invalid_argument("unit feature_id must not be empty");
    }
    if (feature_id.find('/') != std::string::npos ||
        feature_id.find('\\') != std::string::npos) {
        throw std::invalid_argument("unit feature_id must not contain path separators");
    }
    for (const UnitBinding& unit : units_) {
        if (unit.state_ == UnitState::accepting_tasks && unit.feature_id_ == feature_id) {
            throw std::invalid_argument("duplicate unit feature_id: " + feature_id);
        }
    }
    const SimulationUnitId unit_id = static_cast<SimulationUnitId>(units_.size());
    units_.emplace_back(
        UnitBinding{std::move(feature_id), executor_id, rank, caf::actor{}, std::nullopt});
    return UnitHandle{graph_, unit_id};
}

void Job::prepare_submission() {
    require_setup();
    if (!job_controller_) {
        throw std::invalid_argument("Runtime requires a non-null JobController");
    }
    graph_->submitted_ = true;
}

JobHandle Runtime::submit(Job& job) const {
    if (!is_coordinator()) {
        throw std::logic_error("only the coordinator can submit jobs");
    }
    job.prepare_submission();
    const JobId job_id = next_job_id_.fetch_add(1, std::memory_order_relaxed);

    // Create a promise/future pair for this submitted job
    std::promise<JobRecord> promise;

    JobHandle handle = promise.get_future();
    {
        std::lock_guard<std::mutex> lock(pending_results_mutex_);
        // Register this in-progress job in the dictionary: job_id -> promise
        pending_jobs_.emplace(job_id, std::move(promise));
    }

    // CAF may copy local messages; the receiving actor adopts the prepared Job state
    auto shared_job = std::make_shared<Job>(std::move(job));
    caf::anon_mail(caf::get_atom_v, job_id, std::move(shared_job))
        .send(orchestrator_actor_);
    return handle;
}

WorkflowHandle Runtime::submit(std::unique_ptr<WorkflowController>&& controller) const {
    if (!is_coordinator()) {
        throw std::logic_error("only the coordinator can submit workflows");
    }
    if (!controller) {
        throw std::invalid_argument("Runtime requires a non-null WorkflowController");
    }

    const core::WorkflowRequestId request_id =
        next_workflow_request_id_.fetch_add(1, std::memory_order_relaxed);
    std::promise<WorkflowRecord> promise;
    WorkflowHandle handle = promise.get_future();
    {
        std::lock_guard<std::mutex> lock(pending_results_mutex_);
        pending_workflows_.emplace(request_id, std::move(promise));
    }

    auto submission = std::make_shared<core::WorkflowSubmission>(
        core::WorkflowSubmission{std::move(controller)});
    // Runtime -> orchestrator_actor: start a top-level workflow
    caf::anon_mail(caf::get_atom_v, request_id, std::move(submission))
        .send(orchestrator_actor_);
    return handle;
}

} // namespace miaow
