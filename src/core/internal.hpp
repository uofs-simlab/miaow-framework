#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <set>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <caf/all.hpp>
#include <caf/actor_from_state.hpp>
#include <caf/allowed_unsafe_message_type.hpp>

#include "miaow.hpp"

namespace miaow::core {

// The job owns this storage. Handles only keep weak references across job moves.
struct TaskGraph {
    std::vector<Task> tasks_;
    std::vector<std::optional<TaskRecord>> task_records_;
    std::vector<TaskTiming> task_timings_;
    std::vector<std::pair<TaskId, std::vector<TaskId>>> deferred_releases_;

    // After submission only the controller currently running on this thread may edit.
    std::atomic<bool> submitted_{false};
    static inline thread_local const TaskGraph* active_controller_ = nullptr;

    void require_access() const {
        if (submitted_ && active_controller_ != this) {
            throw std::logic_error("submitted jobs can only be edited by their controller");
        }
    }
};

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
CAF_ADD_TYPE_ID(miaow_internal_module, (std::optional<miaow::ProcessRank>))
CAF_ADD_TYPE_ID(miaow_internal_module, (std::vector<miaow::SimulationUnitId>))
CAF_ADD_ATOM(miaow_internal_module, miaow::core, create_unit_atom, "createunit")
CAF_ADD_ATOM(miaow_internal_module, miaow::core, prepare_inputs_atom, "prepinputs")
CAF_ADD_ATOM(miaow_internal_module, miaow::core, unit_failed_atom, "unitfail")
// Fixed processes advertise their peer endpoint to rank zero.
CAF_ADD_ATOM(miaow_internal_module, miaow::core, register_process_atom, "register")
// A subprocess identifies its pending launch and the executor in its own registry.
CAF_ADD_ATOM(miaow_internal_module, miaow::core, register_subprocess_atom, "regchild")
CAF_ADD_ATOM(miaow_internal_module, miaow::core, spawn_result_atom, "spawnres")
CAF_ADD_ATOM(miaow_internal_module, miaow::core, kill_result_atom, "killres")
// The manager reports termination after releasing the unit's resources.
CAF_ADD_ATOM(miaow_internal_module, miaow::core, unit_exit_atom, "unitexit")
CAF_ADD_ATOM(miaow_internal_module, miaow::core, process_exit_atom, "procexit")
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

// Application promises for root jobs submitted through Runtime::submit()
using PendingJobs = std::unordered_map<JobId, std::promise<JobRecord>>;

// Application promises for root workflows submitted through Runtime::submit()
using PendingWorkflows =
    std::unordered_map<WorkflowRequestId, std::promise<WorkflowRecord>>;

// File paths and metadata for subprocess logs
struct SubprocessPaths {
    // Subprocess stdout log used for diagnostics
    std::filesystem::path stdout_path_;

    // Subprocess stderr log used when setup or execution fails
    std::filesystem::path stderr_path_;
    bool temporary_control_dir_{false};
};

inline constexpr std::chrono::seconds registration_timeout{60};

// The coordinator assigns units to ranks. Each manager supervises its own units.
class ProcessManager {
  public:
    caf::event_based_actor* self_;
    PmixSession* session_;
    std::shared_ptr<const TaskExecutorRegistry> registry_;
    std::chrono::milliseconds startup_timeout_;
    std::chrono::milliseconds shutdown_grace_period_;

    caf::behavior make_behavior();

    // Launch ID of the current process. The coordinator process and all other
    // processes started in the initial application launch (e.g., by Slurm or
    // PRRTE) use zero. Subprocesses launched by MIAOW receive a nonzero ID.
    std::uint64_t process_launch_id_;
    caf::actor launching_manager_;
    std::uint16_t subprocess_port_{0};

    // Only the coordinator stores the manager and peer endpoint for each rank.
    std::vector<caf::actor> managers_;
    std::vector<std::pair<std::string, std::uint16_t>> endpoints_;
    std::size_t next_rank_{0};
    bool closing_{false};
    void print_processes() const;

    // Only rank zero keeps placement, keyed by the job and its unit IDs.
    struct Placement {
        ~Placement();
        std::string log_directory_;
        std::map<SimulationUnitId, std::pair<ProcessRank, std::uint64_t>> units_;
        std::set<std::tuple<ProcessRank, ProcessRank, std::uint64_t, std::uint64_t>>
            connected_;
    };
    std::unordered_map<JobId, Placement> placements_;

    // The coordinator process uses one counter across all jobs and ranks.
    // It assigns each ID before asking the selected rank to launch the subprocess.
    std::uint64_t next_subprocess_launch_id_{1};

    std::size_t registered_{1};
    caf::typed_response_promise<caf::pong_atom> startup_;

    void prepare_inputs(JobId job, SimulationUnitId receiver,
                        std::vector<SimulationUnitId> sources,
                        caf::typed_response_promise<caf::pong_atom> reply);

    struct Child {
        ~Child();
        caf::actor job_actor_;
        SimulationUnitId unit_id_;
        caf::actor simulation_unit_actor_;
        caf::disposable job_monitor_;
        caf::disposable timer_;
        caf::typed_response_promise<caf::actor> registration_;
        std::optional<SubprocessPaths> paths_;
        std::string namespace_;
        bool keep_logs_{false};
        bool stopping_{false};
        std::string failure_;
        bool termination_requested_{false};
    };

    std::unordered_map<std::uint64_t, Child> children_;
    std::unordered_map<std::string, int> early_exits_;

    caf::result<caf::actor> spawn(TaskExecutorId executor_id, SimulationUnitId unit_id,
                                  const std::string& log_directory, caf::actor parent_actor,
                                  std::uint64_t requested_launch_id);
    caf::actor local_actor(std::uint64_t id) const;
    void stop(std::uint64_t id, std::string failure = {}, bool interrupted = false);
    void terminate(std::uint64_t id);
    void finish(std::uint64_t id, std::optional<int> status);
};

// Root actor owned by Runtime: starts jobs and workflows and delivers their results
class Orchestrator {
  public:
    Orchestrator(caf::event_based_actor* self, RuntimeOptions runtime_options,
                 std::string run_directory, caf::actor process_manager,
                 bool multiple_processes, std::atomic<JobId>* next_job_id,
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
    caf::actor process_manager_;
    bool multiple_processes_;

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
