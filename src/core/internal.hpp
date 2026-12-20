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
// Job deadline for the receiving job actor
CAF_ADD_ATOM(miaow_internal_module, miaow::core, job_timeout_atom, "jobtout")
// Shutdown request for an orchestrator, job, or simulation unit actor
CAF_ADD_ATOM(miaow_internal_module, miaow::core, shutdown_atom, "shutdown")
// Child registration carrying a launch ID and simulation-unit actor
CAF_ADD_ATOM(miaow_internal_module, miaow::core, register_subprocess_unit_atom, "regsubpr")
// The manager reports termination after releasing the unit's resources.
CAF_ADD_ATOM(miaow_internal_module, miaow::core, unit_exit_atom, "unitexit")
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
CAF_ADD_TYPE_ID(miaow_internal_module, (std::optional<caf::config_value>))
CAF_ADD_ATOM(miaow_internal_module, miaow::core, fetch_output_atom, "fetchout")
CAF_ADD_ATOM(miaow_internal_module, miaow::core, missing_output_atom, "missingout")
CAF_ADD_ATOM(miaow_internal_module, miaow::core, release_output_atom, "releaseout")
CAF_ADD_TYPE_ID(miaow_internal_module,
                (std::vector<std::tuple<std::size_t, miaow::TaskId, caf::actor>>))
CAF_ADD_ATOM(miaow_internal_module, miaow::core, inputs_ready_atom, "inputsready")
CAF_ADD_ATOM(miaow_internal_module, miaow::core, task_finished_atom, "taskdone")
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

// Each process creates units from its own registry. Only the launching process
// owns the PID and can report when the operating system has reaped the child.
class ProcessManager {
  public:
    caf::event_based_actor* self_;
    const DistributedRuntime* distributed_;
    std::shared_ptr<const TaskExecutorRegistry> registry_;
    std::chrono::milliseconds shutdown_grace_period_;

    caf::behavior make_behavior();

    struct Child {
        ~Child();
        caf::actor job_actor_;
        SimulationUnitId unit_id_;
        caf::actor simulation_unit_actor_;
        caf::disposable job_monitor_;
        caf::disposable exit_poll_;
        caf::typed_response_promise<caf::actor, std::uint64_t> registration_;
        std::optional<SubprocessPaths> paths_;
        std::optional<pid_t> pid_;
        bool keep_logs_{false};
        bool stopping_{false};
        std::string failure_;
        std::optional<std::chrono::steady_clock::time_point> deadline_;
    };

    std::unordered_map<std::uint64_t, Child> children_;

    caf::result<caf::actor, std::uint64_t> spawn(TaskExecutorId executor_id,
                                                 SimulationUnitId unit_id,
                                                 const std::string& log_directory,
                                                 caf::actor parent_actor,
                                                 std::uint64_t launch_id);
    caf::actor local_actor(std::uint64_t id) const;
    void stop(std::uint64_t id, std::string failure = {}, bool interrupted = false);
    void poll_exit(std::uint64_t id);
    void finish(std::uint64_t id, std::optional<int> wait_status);
};

// Root actor owned by Runtime: starts jobs and workflows and delivers their results
class Orchestrator {
  public:
    Orchestrator(caf::event_based_actor* self, RuntimeOptions runtime_options,
                 std::string run_directory, const DistributedRuntime* distributed,
                 std::atomic<JobId>* next_job_id, std::mutex* pending_results_mutex,
                 PendingJobs* pending_jobs, PendingWorkflows* pending_workflows);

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
    const DistributedRuntime* distributed_;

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
