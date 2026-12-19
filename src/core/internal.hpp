#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <sys/types.h>

#include <caf/all.hpp>
#include <caf/actor_from_state.hpp>
#include <caf/allowed_unsafe_message_type.hpp>

#include "miaow.hpp"

namespace miaow::core {

// Transfer the controller through a local CAF message
struct WorkflowSubmission {
    std::unique_ptr<WorkflowController> controller_;
};

} // namespace miaow::core

// Prepared jobs stay in the parent process and pass only through local messages
CAF_ALLOW_UNSAFE_MESSAGE_TYPE(std::shared_ptr<miaow::Job>)
CAF_ALLOW_UNSAFE_MESSAGE_TYPE(std::shared_ptr<miaow::core::WorkflowSubmission>)

// Register the internal types and atoms carried by MIAOW actor messages
CAF_BEGIN_TYPE_ID_BLOCK(miaow_internal_module, caf::id_block::miaow_module::end)
CAF_ADD_TYPE_ID(miaow_internal_module, (std::shared_ptr<miaow::Job>))
CAF_ADD_TYPE_ID(miaow_internal_module, (std::optional<miaow::ProcessRank>))
// Job deadline for the receiving job actor
CAF_ADD_ATOM(miaow_internal_module, miaow::core, job_timeout_atom, "jobtout")
// Shutdown request for an orchestrator, job, or simulation unit actor
CAF_ADD_ATOM(miaow_internal_module, miaow::core, shutdown_atom, "shutdown")
// Child registration carrying a launch ID and simulation-unit actor
CAF_ADD_ATOM(miaow_internal_module, miaow::core, register_subprocess_unit_atom, "regsubpr")
// Startup deadline for the one child owned by this supervisor
CAF_ADD_ATOM(miaow_internal_module, miaow::core, subprocess_startup_timeout_atom,
             "substart")
// Poll the stopping child process for exit
CAF_ADD_ATOM(miaow_internal_module, miaow::core, poll_subprocess_exit_atom, "pollsub")
// Request one shared worker slot for the supplied job ID
CAF_ADD_ATOM(miaow_internal_module, miaow::core, request_worker_slot_atom, "reqslot")
// Grant one reserved worker slot
CAF_ADD_ATOM(miaow_internal_module, miaow::core, grant_worker_slot_atom, "grantslot")
// Return one shared worker slot for the supplied job ID
CAF_ADD_ATOM(miaow_internal_module, miaow::core, return_worker_slot_atom, "retslot")
CAF_ADD_TYPE_ID(miaow_internal_module, (std::shared_ptr<miaow::core::WorkflowSubmission>))
CAF_ADD_ATOM(miaow_internal_module, miaow::core, submit_child_atom, "subchild")
// Unit-local execution and producer-owned task outputs.
CAF_ADD_ATOM(miaow_internal_module, miaow::core, execute_task_atom, "execute")
CAF_ADD_ATOM(miaow_internal_module, miaow::core, fetch_output_atom, "fetchout")
CAF_ADD_ATOM(miaow_internal_module, miaow::core, release_output_atom, "releaseout")
CAF_ADD_TYPE_ID(miaow_internal_module,
                (std::vector<std::tuple<std::size_t, miaow::TaskId, caf::actor>>))
CAF_ADD_ATOM(miaow_internal_module, miaow::core, task_timeout_atom, "tasktout")
CAF_END_TYPE_ID_BLOCK(miaow_internal_module)

namespace miaow::core {

// Check if the given policy string is a valid CAF scheduler policy
inline bool is_scheduler_policy(std::string_view policy) {
    return policy == "sharing" || policy == "stealing";
}

// Address used for communication between parent and subprocesses on the same machine
inline constexpr const char* subprocess_registration_host = "127.0.0.1";

// Prefix used to identify failures from the subprocess execution path
inline constexpr const char* subprocess_error_prefix = "Subprocess error";

// Application promises for root jobs submitted through Runtime::submit_job()
using PendingJobs = std::unordered_map<JobId, std::promise<JobRecord>>;

// Application promises for root workflows submitted through Runtime::submit_workflow()
using PendingWorkflows =
    std::unordered_map<WorkflowRequestId, std::promise<WorkflowRecord>>;

// File paths and metadata for subprocess logs
struct SubprocessPaths {
    // Subprocess stdout log used for diagnostics
    std::filesystem::path stdout_path_;

    // Subprocess stderr log used when setup or execution fails
    std::filesystem::path stderr_path_;

    // True when both log paths share a temporary directory created by MIAOW; cleanup
    // removes the directory when subprocess logs do not need to be retained
    bool temporary_control_dir_{false};
};

// Runtime-local identifier allocated before a child can register its simulation-unit actor
using SubprocessLaunchId = std::uint64_t;

// One actor on the launching rank owns the child PID until waitpid reaps it.
class Subprocess {
  public:
    Subprocess(caf::event_based_actor* self,
               TaskExecutorRegistry::SubprocessRegistration registration,
               std::uint16_t port, std::chrono::milliseconds task_timeout,
               std::chrono::milliseconds grace_period, std::string log_directory,
               caf::actor job_actor);
    ~Subprocess();
    caf::behavior make_behavior();

  private:
    void start(SimulationUnitId unit_id);
    void dispatch_task(TaskId id, Task task,
                       std::vector<std::tuple<std::size_t, TaskId, caf::actor>> inputs,
                       bool collect, caf::typed_response_promise<TaskResult> reply);
    void stop(std::string failure = {});
    void poll_exit();
    void finish(std::optional<int> wait_status);

    caf::event_based_actor* self_;
    TaskExecutorRegistry::SubprocessRegistration registration_;
    std::chrono::milliseconds task_timeout_;
    std::uint16_t port_;
    std::chrono::milliseconds grace_period_;
    std::string log_directory_;
    std::function<void()> first_dispatch_;
    std::optional<TaskId> active_task_;
    caf::disposable deadline_;
    std::optional<SubprocessPaths> paths_;
    std::optional<pid_t> pid_;
    caf::actor simulation_unit_actor_;
    bool keep_logs_{false};
    bool stopping_{false};
    std::string failure_;
    std::optional<std::chrono::steady_clock::time_point> shutdown_deadline_;
};

// Resolve the launch ID in the actor system that owns the child.
caf::behavior subprocess_registration(caf::event_based_actor* self);

// Root actor owned by Runtime: starts jobs and workflows and delivers their results
class Orchestrator {
  public:
    Orchestrator(caf::event_based_actor* self, RuntimeOptions runtime_options,
                 std::string run_directory,
                 std::shared_ptr<const TaskExecutorRegistry> task_executor_registry,
                 caf::actor subprocess_registration_actor,
                 std::uint16_t subprocess_registration_port,
                 const DistributedRuntime* distributed, std::atomic<JobId>* next_job_id,
                 std::mutex* pending_results_mutex, PendingJobs* pending_jobs,
                 PendingWorkflows* pending_workflows);

    caf::behavior make_behavior();

  private:
    void start_job(JobId job_id, std::shared_ptr<Job> prepared_job,
                   std::function<void(caf::expected<JobRecord>)> complete);
    void finish_application_job(JobId job_id, caf::expected<JobRecord> result);
    void start_workflow(std::shared_ptr<WorkflowSubmission> submission,
                        std::optional<WorkflowRequestId> application_request_id,
                        caf::typed_response_promise<WorkflowRecord> parent_result = {});
    void finish_workflow(caf::actor_id workflow_id, caf::expected<WorkflowRecord> result);
    void grant_worker_slots();
    void forget_job(JobId job_id);

    caf::event_based_actor* self_;
    RuntimeOptions runtime_options_;
    std::string run_directory_;
    std::shared_ptr<const TaskExecutorRegistry> task_executor_registry_;
    caf::actor subprocess_registration_actor_;
    std::uint16_t subprocess_registration_port_;

    const DistributedRuntime* distributed_;
    ProcessRank next_process_rank_{0};

    // Runtime-owned job ID counter shared by root jobs and workflow child jobs
    std::atomic<JobId>* next_job_id_;

    // Runtime owns these maps and their mutex through actor shutdown. They hold application
    // promises for root submissions; workflow children use CAF response promises.
    std::mutex* pending_results_mutex_;
    PendingJobs* pending_jobs_;
    PendingWorkflows* pending_workflows_;

    struct ActiveJob {
        caf::actor job_actor_;
        // Reservations charged to this job, including grants in transit
        std::size_t granted_worker_slots_{0};
    };
    // Active job actors at every depth, including workflow children
    std::unordered_map<JobId, ActiveJob> active_jobs_;

    struct ActiveWorkflow {
        caf::actor workflow_actor_;
        std::optional<WorkflowRequestId> application_request_id_;
        caf::typed_response_promise<WorkflowRecord> parent_result_;
    };
    // Active workflow actors at every depth, including nested workflows
    std::unordered_map<caf::actor_id, ActiveWorkflow> active_workflows_;

    // One request per job at a time. Grant slots in request order.
    std::deque<JobId> worker_slot_requests_;

    // Total reservations charged to all active jobs
    std::size_t granted_worker_slots_{0};
};

} // namespace miaow::core
