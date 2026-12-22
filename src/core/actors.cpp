#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "internal.hpp"

namespace miaow {

namespace {

// A CAF actor can resume on a different thread for each controller call.
class ControllerScope {
  public:
    explicit ControllerScope(const core::TaskGraph& graph)
        : previous_(std::exchange(core::TaskGraph::active_controller_, &graph)) {}
    ~ControllerScope() {
        core::TaskGraph::active_controller_ = previous_;
    }

  private:
    const core::TaskGraph* previous_;
};

bool is_receiver_down_or_broken_promise(const caf::error& error) {
    return error == caf::sec::request_receiver_down || error == caf::sec::broken_promise;
}

} // namespace

// Release execution resources while retaining the unit's identity
void Job::shutdown_unit(std::size_t unit_index, std::string failure) {
    UnitBinding& unit = units_[unit_index];
    unit.state_ = failure.empty() ? UnitState::stopping : UnitState::reaping;
    unit.deadline_.dispose();
    if (unit.simulation_unit_actor_ || unit.active_task_index_) {
        self_
            ->mail(core::shutdown_atom_v, job_id_, unit_index, unit.simulation_unit_actor_,
                   std::move(failure), unit.active_task_index_.has_value())
            .send(process_manager_);
    }
}

void Job::shutdown_units() {
    for (std::size_t index = 0; index < units_.size(); ++index) {
        shutdown_unit(index);
    }
}

// Prepare tasks appended by the caller or controller before dispatch
void Job::prepare_tasks(std::size_t first_task_index) {
    if (first_task_index >= graph_->tasks_.size()) {
        return;
    }
    const bool needs_dependency_failure_check = needs_dependency_failure_check_;
    for (std::size_t index = first_task_index; index < graph_->tasks_.size(); ++index) {
        if (!record_dependency_failure(index)) {
            pending_task_indices_.push_back(index);
        }
    }

    // Earlier queued tasks cannot depend on newly appended tasks
    needs_dependency_failure_check_ = needs_dependency_failure_check;
}

void Job::fail(std::string reason) {
    require_access();
    if (!self_) {
        throw std::logic_error("Job::fail requires a running controller hook");
    }
    begin_job_error_shutdown("JobController error: " + std::move(reason));
}

// Wait for remaining unit actors to terminate before delivering the job result
void Job::complete_job() {
    finishing_ = true;
    job_timeout_.dispose();
    shutdown_units();
    finish_job();
}

void Job::finish_job() {
    // If the job is not in the finishing state, do not proceed with finalization
    if (!finishing_) {
        return;
    }
    // A first dispatch can still be waiting for its actor handle.
    for (const UnitBinding& unit : units_) {
        if (unit.simulation_unit_actor_ || unit.active_task_index_) {
            return;
        }
    }

    // Shutdown can precede the initial execution request
    if (!response_promise_) {
        self_->quit();
        return;
    }

    // If there are no error messages, attempt to finalize the job
    if (!pending_error_message_) {
        try {
            // Job deadlines record terminal failures without a controller callback
            process_deferred_releases();
            caf::config_value output = job_controller_->finalize();
            const std::chrono::duration<double> run_time =
                std::chrono::steady_clock::now() - job_start_time_;
            JobRecord record{job_id_, std::move(graph_->task_records_),
                             std::move(graph_->task_timings_), run_time, std::move(output)};
            if (!run_directory_.empty()) {
                write_job_record(record);
            }
            response_promise_->deliver(std::move(record));
        } catch (const std::exception& exception) {
            pending_error_message_ =
                "Job finalization error: " + std::string(exception.what());
        } catch (...) {
            pending_error_message_ = "Job finalization error: unknown exception";
        }
    }
    // Fail the job if an error message is present
    if (pending_error_message_) {
        response_promise_->deliver(
            caf::make_error(caf::sec::runtime_error, std::move(*pending_error_message_)));
    }
    response_promise_.reset();
    self_->quit();
}

void Job::begin_job_error_shutdown(std::string error_message) {
    if (!pending_error_message_) {
        pending_error_message_ = std::move(error_message);
        complete_job();
    }
}

// Record each task once, including queued tasks invalidated by unit loss or a deadline
void Job::record_task(std::size_t task_index, TaskResult task_result) {
    if (graph_->task_records_.at(task_index)) {
        return;
    }

    // Once this consumer succeeds or fails, it cannot issue another fetch. If it
    // held the last reference to an explicitly released value, the producer can
    // erase its snapshot even when the consumer failed before execution.
    for (const auto& [argument, producer] : graph_->tasks_[task_index].output_references_) {
        const auto found = unfinished_output_references_.find(producer);
        if (--found->second == 0) {
            unfinished_output_references_.erase(found);
            if (task_data_released_[producer]) {
                release_producer_output(producer);
            }
        }
    }
    TaskTiming& timing = graph_->task_timings_[task_index];
    const auto offset = [this](std::chrono::steady_clock::time_point time) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(time - job_start_time_)
            .count();
    };
    timing.completion_offset_ns_ = offset(std::chrono::steady_clock::now());
    if (task_result.execution_end_ != std::chrono::steady_clock::time_point{}) {
        timing.execution_start_offset_ns_ = offset(task_result.execution_start_);
        timing.execution_end_offset_ns_ = offset(task_result.execution_end_);
    }
    if (graph_->tasks_[task_index].deliver_output_to_job_) {
        collected_outputs_.emplace(task_index, std::move(task_result.output_));
    }
    graph_->task_records_[task_index] = std::move(task_result.record_);
    completed_tasks_.push_back(
        TaskHandle{UnitHandle{graph_, graph_->tasks_[task_index].unit_id_}, task_index});
    if (graph_->task_records_[task_index]->status_ == TaskStatus::failed) {
        needs_dependency_failure_check_ = true;
    }
}

void Job::release_producer_output(TaskId producer) {
    const caf::actor& actor =
        units_[graph_->tasks_[producer].unit_id_].simulation_unit_actor_;
    if (actor) {
        self_->mail(core::release_output_atom_v, producer).send(actor);
    }
}

// Record blocked tasks in submission order to propagate dependency failures
bool Job::record_dependency_failure(std::size_t task_index) {
    for (TaskId dependency : graph_->tasks_[task_index].dependencies_) {
        const std::optional<TaskRecord>& result = graph_->task_records_[dependency];
        if (result && result->status_ == TaskStatus::failed) {
            record_task(task_index,
                        make_failed_task_result("prerequisite task " +
                                                    std::to_string(dependency) + " failed",
                                                "Dependency error"));
            return true;
        }
    }
    for (const auto& reference : graph_->tasks_[task_index].output_references_) {
        const TaskId producer = reference.second;
        if (task_data_released_[producer]) {
            record_task(task_index, make_failed_task_result("output of task " +
                                                                std::to_string(producer) +
                                                                " was released",
                                                            "Dependency error"));
            return true;
        }
    }
    return false;
}

void Job::process_deferred_releases() {
    std::erase_if(graph_->deferred_releases_, [this](const auto& release) {
        const auto& [producer, consumers] = release;

        // Release the producer's data only if it is finished and all consumers have
        // finished processing it.
        if (!graph_->task_records_.at(producer).has_value()) {
            return false;
        }

        for (TaskId consumer : consumers) {
            if (!graph_->task_records_.at(consumer).has_value()) {
                return false;
            }
        }

        release_task_data_by_id(producer);
        return true;
    });
}

// Fail accepted work once; hold occupied capacity until the unit actor terminates
void Job::fail_unit(std::size_t unit_index, std::string reason) {
    UnitBinding& unit = units_[unit_index];
    if (finishing_ || unit.state_ == UnitState::failed ||
        unit.state_ == UnitState::stopping) {
        return;
    }
    unit.state_ = UnitState::failed;

    // Wake consumers still waiting for an output from the failed unit.
    for (const UnitBinding& consumer : units_) {
        if (!consumer.active_task_index_ || !consumer.simulation_unit_actor_) {
            continue;
        }
        for (const auto& [argument, producer] :
             graph_->tasks_[*consumer.active_task_index_].output_references_) {
            if (graph_->tasks_[producer].unit_id_ == unit_index) {
                self_->mail(core::missing_output_atom_v, producer)
                    .send(consumer.simulation_unit_actor_);
            }
        }
    }

    pending_unit_failures_.push_back(UnitFailure{UnitHandle{graph_, unit_index}, reason});
    if (unit.active_task_index_) {
        record_task(*unit.active_task_index_,
                    make_failed_task_result(reason, "Unit failure"));
    }
    std::erase_if(pending_task_indices_, [this, unit_index,
                                          &reason](std::size_t task_index) {
        if (graph_->tasks_[task_index].unit_id_ != unit_index) {
            return false;
        }
        record_task(task_index, make_failed_task_result(reason, "Unit failure"));
        return true;
    });
}

void Job::unit_terminated(std::size_t unit_index, const caf::error& reason) {
    UnitBinding& unit = units_[unit_index];
    unit.deadline_.dispose();
    unit.simulation_unit_actor_ = {};
    unit.program_ids_.clear();
    fail_unit(unit_index, "simulation unit terminated: " + caf::to_string(reason));
    // A timed-out task keeps its slot while the unit finishes shutting down.
    if (unit.active_task_index_) {
        unit.active_task_index_.reset();
        --active_task_count_;
        return_worker_slot();
    }
    advance();
}

// Prepare and dispatch controller-added tasks only after the callback returns
void Job::advance() {
    if (finishing_) {
        finish_job();
        return;
    }
    for (;;) {
        if (needs_dependency_failure_check_) {
            // One ordered pass propagates failed prerequisites and released-output failures
            std::erase_if(pending_task_indices_, [this](std::size_t task_index) {
                return record_dependency_failure(task_index);
            });
            needs_dependency_failure_check_ = false;
        }

        const bool batch_finished =
            pending_task_indices_.empty() && active_task_count_ == 0;
        const bool has_updates =
            !completed_tasks_.empty() || !pending_unit_failures_.empty();
        if (!has_updates || (job_controller_->task_generation_policy() ==
                                 TaskGenerationPolicy::batch_synchronous &&
                             !batch_finished)) {
            break;
        }
        try {
            const std::size_t first_task_index = graph_->tasks_.size();
            {
                const ControllerScope scope(*graph_);
                job_controller_->callback(*this, completed_tasks_, pending_unit_failures_);
            }
            completed_tasks_.clear();
            pending_unit_failures_.clear();
            if (finishing_) {
                return;
            }
            process_deferred_releases();
            prepare_tasks(first_task_index);
        } catch (const std::exception& exception) {
            begin_job_error_shutdown("JobController error: " +
                                     std::string(exception.what()));
            return;
        } catch (...) {
            begin_job_error_shutdown("JobController error: unknown exception");
            return;
        }
    }

    // A closing unit must finish its own work and serve all consumers admitted
    // before removal. Consumers release their references when they become terminal.
    for (std::size_t index = 0; index < units_.size(); ++index) {
        if (units_[index].state_ == UnitState::removal_requested &&
            !units_[index].active_task_index_ &&
            std::none_of(pending_task_indices_.begin(), pending_task_indices_.end(),
                         [this, index](std::size_t task_index) {
                             return graph_->tasks_[task_index].unit_id_ == index;
                         }) &&
            std::none_of(unfinished_output_references_.begin(),
                         unfinished_output_references_.end(),
                         [this, index](const auto& entry) {
                             return graph_->tasks_[entry.first].unit_id_ == index;
                         })) {
            shutdown_unit(index);
        }
    }
    dispatch_tasks();
}

// A unit runs one task at a time. Only a successful first use confirms the ID.
std::optional<std::size_t> Job::UnitBinding::prepare_program(Task& task) const {
    const auto found = program_ids_.find(task.program_->instructions_);
    if (found != program_ids_.end()) {
        task.program_id_ = found->second;
        task.program_.reset();
        return std::nullopt;
    }
    task.program_id_ = program_ids_.size();
    return task.program_id_;
}

void Job::complete_task(std::size_t unit_index, std::size_t task_index,
                        TaskResult task_result, std::optional<std::size_t> new_program_id) {
    UnitBinding& unit = units_[unit_index];
    if (finishing_ || unit.state_ == UnitState::reaping ||
        unit.active_task_index_ != task_index || graph_->task_records_[task_index]) {
        return;
    }
    unit.deadline_.dispose();
    if (new_program_id && task_result.record_.status_ == TaskStatus::succeeded) {
        unit.program_ids_.emplace(graph_->tasks_[task_index].program_->instructions_,
                                  *new_program_id);
    }
    record_task(task_index, std::move(task_result));
    unit.active_task_index_.reset();
    --active_task_count_;
    // Share the freed capacity before advance() can request another slot.
    return_worker_slot();
    advance();
}

// Return one slot after a task stops or a grant goes unused.
void Job::return_worker_slot() {
    if (runtime_options_.max_total_workers().has_value()) {
        // job_actor -> orchestrator_actor: return one slot for this job
        self_->mail(core::return_worker_slot_atom_v, job_id_).send(orchestrator_actor_);
    }
}

void Job::dispatch_tasks() {
    // An empty queue only needs finalization once active work has drained
    if (pending_task_indices_.empty()) {
        if (active_task_count_ == 0) {
            complete_job();
        }
        return;
    }
    const std::size_t worker_limit = max_workers();
    if (active_task_count_ >= worker_limit) {
        return;
    }

    // Stop scanning the task queue once every eligible unit is occupied
    std::size_t idle_unit_count = 0;
    for (const UnitBinding& unit : units_) {
        if (!unit.active_task_index_ && (unit.state_ == UnitState::accepting_tasks ||
                                         unit.state_ == UnitState::removal_requested)) {
            ++idle_unit_count;
        }
    }

    // If there are pending tasks, available workers, and idle units,
    // attempt to dispatch them
    while (!pending_task_indices_.empty() && active_task_count_ < worker_limit &&
           idle_unit_count > 0) {
        // Select the first ready task, allowing it to overtake blocked tasks
        auto pending = pending_task_indices_.begin();
        // Cache end() for this read-only search; obtain it anew after each erasure.
        const auto pending_end = pending_task_indices_.end();
        for (; pending != pending_end; ++pending) {
            const Task& task = graph_->tasks_[*pending];
            const std::size_t unit_index = task.unit_id_;

            const UnitBinding& unit = units_[unit_index];
            if (unit.active_task_index_) {
                continue;
            }
            if (unit.state_ != UnitState::accepting_tasks &&
                unit.state_ != UnitState::removal_requested) {
                continue;
            }

            // advance() has already removed tasks whose prerequisites failed
            const bool prerequisites_complete =
                std::all_of(task.dependencies_.begin(), task.dependencies_.end(),
                            [this](TaskId prerequisite) {
                                return graph_->task_records_[prerequisite].has_value();
                            });
            if (prerequisites_complete) {
                break;
            }
        }

        if (pending == pending_end) {
            break;
        }

        // Leave the task queued until the grant arrives and readiness is rechecked.
        if (runtime_options_.max_total_workers().has_value() && !worker_slot_granted_) {
            if (!worker_slot_requested_) {
                worker_slot_requested_ = true;
                // job_actor -> orchestrator_actor: request one slot for a ready task
                self_->mail(core::request_worker_slot_atom_v, job_id_)
                    .send(orchestrator_actor_);
            }
            return;
        }

        const std::size_t task_index = *pending;
        const std::size_t unit_index = graph_->tasks_[task_index].unit_id_;

        UnitBinding& unit = units_[unit_index];
        // Remove the selected task from the queue and occupy one task slot
        unit.active_task_index_ = task_index;
        pending_task_indices_.erase(pending);
        // Any shared reservation now belongs to the dispatched task.
        worker_slot_granted_ = false;
        ++active_task_count_;
        --idle_unit_count;

        if (unit.simulation_unit_actor_) {
            prepare_inputs(task_index);
            continue;
        }

        // The manager returns the actor that will execute this unit's tasks.
        self_
            ->mail(core::create_unit_atom_v, job_id_, unit_index, unit.task_executor_id_,
                   unit.process_rank_, run_directory_)
            .request(process_manager_, caf::infinite)
            .then(
                [this, unit_index, task_index](caf::actor actor) {
                    UnitBinding& binding = units_[unit_index];
                    binding.simulation_unit_actor_ = std::move(actor);
                    if (finishing_) {
                        shutdown_unit(unit_index);
                    } else {
                        prepare_inputs(task_index);
                    }
                },
                [this, unit_index](const caf::error& error) {
                    if (error == caf::sec::invalid_argument) {
                        begin_job_error_shutdown(caf::to_string(error));
                    }
                    unit_terminated(unit_index, error);
                });
    }

    // After dispatch, no active tasks implies no queued work remains
    if (active_task_count_ == 0) {
        complete_job();
    }
}

void Job::prepare_inputs(std::size_t task_index) {
    const Task& task = graph_->tasks_[task_index];
    if (!multiple_processes_) {
        send_task(task_index);
        return;
    }
    std::vector<SimulationUnitId> producers;
    for (const auto& [argument, producer] : task.output_references_) {
        const SimulationUnitId source = graph_->tasks_[producer].unit_id_;
        if (source != task.unit_id_) {
            producers.push_back(source);
        }
    }
    if (producers.empty()) {
        send_task(task_index);
        return;
    }
    self_->mail(core::prepare_inputs_atom_v, job_id_, task.unit_id_, std::move(producers))
        .request(process_manager_, caf::infinite)
        .then(
            [this, task_index](caf::pong_atom) {
                if (!finishing_ && !graph_->task_records_[task_index]) {
                    send_task(task_index);
                }
            },
            [this, task_index](const caf::error& error) {
                complete_task(graph_->tasks_[task_index].unit_id_, task_index,
                              make_failed_task_result(caf::to_string(error),
                                                      "Input preparation error"));
            });
}

void Job::send_task(std::size_t task_index) {
    const Task& task = graph_->tasks_[task_index];
    const std::size_t unit_index = task.unit_id_;
    UnitBinding& unit = units_[unit_index];

    // Send producer addresses so the consumer can fetch each output from its owner.
    Task execution_task;
    execution_task.unit_id_ = task.unit_id_;
    execution_task.operation_ = task.operation_;
    execution_task.args_ = task.args_;
    execution_task.task_output_dir_ = task.task_output_dir_;
    execution_task.program_ = task.program_;

    // Only actors in different processes need to transmit the instructions.
    std::optional<std::size_t> new_program_id;
    if (task.operation_ == "finalize") {
        unit.program_ids_.clear();
    } else if (task.program_ && task.program_->cache_on_first_use_ &&
               unit.simulation_unit_actor_.node() != self_->node()) {
        new_program_id = unit.prepare_program(execution_task);
    }

    std::vector<std::tuple<std::size_t, TaskId, caf::actor>> inputs;
    for (const auto& [consumer_argument_index, producer] : task.output_references_) {
        // CAF cannot deserialize null placeholders in argument lists. The consumer
        // replaces this value with the producer's output before execution.
        execution_task.args_[consumer_argument_index] = false;
        const UnitBinding& owner = units_[graph_->tasks_[producer].unit_id_];
        // A timed-out native actor can still be finishing its last synchronous call.
        // An urgent shutdown will discard any new fetch queued behind that call.
        const bool available = owner.state_ == UnitState::accepting_tasks ||
                               owner.state_ == UnitState::removal_requested;
        inputs.emplace_back(consumer_argument_index, producer,
                            available ? owner.simulation_unit_actor_ : caf::actor{});
    }

    graph_->task_timings_[task_index].dispatch_offset_ns_ =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - job_start_time_)
            .count();
    self_
        ->mail(caf::get_atom_v, static_cast<TaskId>(task_index), std::move(execution_task),
               std::move(inputs), task.deliver_output_to_job_)
        .request(unit.simulation_unit_actor_, caf::infinite)
        .then(
            [this, unit_index, task_index, new_program_id](TaskResult result) {
                complete_task(unit_index, task_index, std::move(result), new_program_id);
            },
            [this, unit_index, task_index](const caf::error& error) {
                if (finishing_ || graph_->task_records_[task_index]) {
                    return;
                }
                if (error == caf::sec::request_timeout ||
                    is_receiver_down_or_broken_promise(error)) {
                    shutdown_unit(unit_index, caf::to_string(error));
                } else {
                    complete_task(unit_index, task_index,
                                  make_failed_task_result(caf::to_string(error),
                                                          "CAF error"));
                }
            });
}

SimulationUnit::SimulationUnit(SimulationUnit&&) noexcept = default;
SimulationUnit& SimulationUnit::operator=(SimulationUnit&&) noexcept = default;

SimulationUnit::SimulationUnit(caf::event_based_actor* self,
                               TaskExecutorRegistry::TaskExecutorFactory factory,
                               const caf::actor& parent_actor, caf::actor process_manager)
    : factory_(std::move(factory)), self_(self),
      process_manager_(std::move(process_manager)) {
    self_->monitor(parent_actor, [self](const caf::error&) {
        self->mail(core::shutdown_atom_v).urgent().send(self);
    });
}

void SimulationUnit::deliver_result(caf::typed_response_promise<TaskResult> reply,
                                    TaskResult result) {
    // Only failed results need diagnostics from the manager.
    if (result.record_.status_ == TaskStatus::failed) {
        reply.delegate(process_manager_, caf::get_atom_v, std::move(result));
    } else {
        reply.deliver(std::move(result));
    }
}

void SimulationUnit::missing_output(TaskId producer) {
    if (pending_task_ &&
        std::any_of(pending_task_->inputs_.begin(), pending_task_->inputs_.end(),
                    [producer](const auto& input) {
                        return std::get<1>(input) == producer;
                    })) {
        deliver_result(pending_task_->reply_,
                       make_failed_task_result("output of task " +
                                                   std::to_string(producer) +
                                                   " is unavailable",
                                               "Dependency error"));
        pending_task_.reset();
    }
}

void SimulationUnit::fetch_inputs() {
    PendingTask& pending = *pending_task_;
    while (!pending.inputs_.empty()) {
        const auto& [index, producer, owner] = pending.inputs_.back();
        if (!owner) {
            missing_output(producer);
            return;
        }
        if (owner != self_) {
            self_->mail(core::fetch_output_atom_v, pending.id_, producer).send(owner);
            return;
        }
        pending.task_.args_[index] = task_outputs_.at(producer);
        pending.inputs_.pop_back();
    }
    // The job arms the timer before delegating execution back to this unit.
    // Keep the task here so its resolved inputs never travel back to the job.
    const caf::actor caller = caf::actor_cast<caf::actor>(pending.reply_.source());
    const TaskId task_id = pending.id_;
    self_->mail(core::inputs_ready_atom_v, task_id)
        .request(caller, caf::infinite)
        .then(
            [this, task_id, collect = pending.collect_, reply = pending.reply_,
             caller](TaskResult result) mutable {
                // Exclude the cost of storing and returning a potentially large output.
                self_->mail(core::task_finished_atom_v, task_id).send(caller);
                caf::config_value& snapshot = task_outputs_[task_id];
                if (collect) {
                    snapshot = result.output_;
                } else {
                    snapshot = std::exchange(result.output_, caf::config_value{});
                }
                deliver_result(std::move(reply), std::move(result));
            },
            [this, task_id, reply = pending.reply_,
             caller](const caf::error& error) mutable {
                self_->mail(core::task_finished_atom_v, task_id).send(caller);
                // An executor may report losing another actor while this unit remains live.
                if (task_executor_ && error != caf::sec::request_timeout) {
                    deliver_result(std::move(reply),
                                   make_failed_task_result(caf::to_string(error),
                                                           "CAF error"));
                } else {
                    reply.deliver(error);
                }
            });
}

caf::behavior SimulationUnit::make_behavior() {
    task_executor_ = factory_();

    return {[this](caf::open_atom) { return caf::actor_cast<caf::actor>(self_); },
            [this](caf::get_atom, TaskId task_id, Task task,
                   std::vector<std::tuple<std::size_t, TaskId, caf::actor>> inputs,
                   bool deliver_output_to_job) {
                auto reply = self_->make_response_promise<TaskResult>();
                pending_task_ = PendingTask{task_id, std::move(task), std::move(inputs),
                                            deliver_output_to_job, reply};
                fetch_inputs();
                return reply;
            },
            [this](core::fetch_output_atom, TaskId consumer, TaskId producer) {
                const caf::actor receiver =
                    caf::actor_cast<caf::actor>(self_->current_sender());
                const auto found = task_outputs_.find(producer);
                if (found == task_outputs_.end()) {
                    self_->mail(core::missing_output_atom_v, producer).send(receiver);
                    return;
                }
                // CAF cannot decode a bare null config_value across processes.
                std::optional<caf::config_value> value;
                if (found->second != caf::config_value{}) {
                    value = found->second;
                }
                self_->mail(caf::put_atom_v, consumer, std::move(value)).send(receiver);
            },
            [this](caf::put_atom, TaskId consumer, std::optional<caf::config_value> value) {
                // A producer failure may already have cancelled this fetch.
                if (pending_task_ && pending_task_->id_ == consumer) {
                    auto& inputs = pending_task_->inputs_;
                    pending_task_->task_.args_[std::get<0>(inputs.back())] =
                        std::move(value).value_or(caf::config_value{});
                    inputs.pop_back();
                    fetch_inputs();
                }
            },
            [this](core::missing_output_atom, TaskId producer) {
                missing_output(producer);
            },
            [this](core::release_output_atom, TaskId producer) {
                task_outputs_.erase(producer);
            },
            // Execution exceptions fail only the operation.
            [this](core::execute_task_atom) -> caf::result<TaskResult> {
                try {
                    if (!task_executor_) {
                        return caf::sec::request_receiver_down;
                    }
                    Task task = std::move(pending_task_->task_);
                    pending_task_.reset();
                    const auto start = std::chrono::steady_clock::now();
                    caf::result<TaskResult> result = task_executor_->execute(task);
                    const auto end = std::chrono::steady_clock::now();

                    // A delegated response can arrive long after execute() returns.
                    // Only an immediate result measures the work of this task.
                    if (caf::message* message = caf::get_if<caf::message>(&result)) {
                        TaskResult& reply = message->get_mutable_as<TaskResult>(0);
                        reply.execution_start_ = start;
                        reply.execution_end_ = end;
                    }
                    return result;
                } catch (const std::exception& exception) {
                    return make_failed_task_result(exception.what());
                } catch (...) {
                    return make_failed_task_result("unknown TaskExecutor exception");
                }
            },
            [this](core::shutdown_atom) {
                task_executor_.reset();
                self_->quit();
            }};
}

// CAF adopts the caller's Job as its state and supplies execution context
Job::Job(caf::event_based_actor* self, std::string run_directory, JobId job_id,
         std::shared_ptr<Job> job, RuntimeOptions runtime_options,
         caf::actor orchestrator_actor, caf::actor process_manager, bool multiple_processes)
    : Job(std::move(*job)) {
    self_ = self;
    run_directory_ = std::move(run_directory);
    job_id_ = job_id;
    runtime_options_ = std::move(runtime_options);
    // Standalone jobs and workflow children inherit the same runtime default.
    max_workers_ = max_workers_.value_or(runtime_options_.max_workers());
    orchestrator_actor_ = std::move(orchestrator_actor);
    process_manager_ = std::move(process_manager);
    multiple_processes_ = multiple_processes;
}

caf::behavior Job::make_behavior() {
    job_start_time_ = std::chrono::steady_clock::now();

    return {// orchestrator_actor -> job_actor: start dispatching tasks for this job
            [this](caf::get_atom) -> caf::result<JobRecord> {
                if (response_promise_.has_value()) {
                    return caf::make_error(caf::sec::runtime_error,
                                           "job_actor only accepts one get_atom request");
                }

                // Create a deferred CAF response for the orchestrator's pending request
                response_promise_ = self_->make_response_promise<JobRecord>();
                // Keep the response token even if initialization finishes an empty job
                const caf::typed_response_promise<JobRecord> response = *response_promise_;

                // Schedule the hard deadline in the actor that owns the job state
                job_timeout_ = self_->mail(core::job_timeout_atom_v)
                                   .delay(runtime_options_.job_request_timeout_)
                                   .send(self_);

                // Initialize once, then prepare caller-provided and controller-added work
                try {
                    {
                        const ControllerScope scope(*graph_);
                        job_controller_->initialize(*this);
                    }
                    if (pending_error_message_) {
                        return response;
                    }
                    prepare_tasks(0);
                } catch (const std::exception& exception) {
                    begin_job_error_shutdown("JobController error: " +
                                             std::string(exception.what()));
                    return response;
                } catch (...) {
                    begin_job_error_shutdown("JobController error: unknown exception");
                    return response;
                }

                advance();

                // Defer the response until tasks are recorded and unit actors terminate
                return response;
            },
            // Dispatch one ready task with the reserved slot or return it unused.
            [this](core::grant_worker_slot_atom) {
                worker_slot_requested_ = false;
                worker_slot_granted_ = true;
                if (!finishing_) {
                    dispatch_tasks();
                }
                // A timeout or unit failure may have invalidated the queued work.
                if (std::exchange(worker_slot_granted_, false)) {
                    return_worker_slot();
                }
            },
            [this](caf::put_atom, SimulationUnitId unit_id, ProcessRank rank) {
                units_[unit_id].process_rank_ = rank;
            },
            [this](core::unit_failed_atom, SimulationUnitId unit_id,
                   const std::string& reason) {
                fail_unit(unit_id, reason);
                advance();
            },
            [this](core::unit_exit_atom, SimulationUnitId unit_id,
                   const caf::error& reason) { unit_terminated(unit_id, reason); },
            [this](core::inputs_ready_atom, TaskId task_id) -> caf::result<caf::message> {
                if (finishing_ || graph_->task_records_[task_id]) {
                    return caf::sec::request_receiver_down;
                }
                UnitBinding& unit = units_[graph_->tasks_[task_id].unit_id_];
                unit.deadline_ = self_->mail(core::task_timeout_atom_v, task_id)
                                     .delay(runtime_options_.task_request_timeout_)
                                     .send(self_);
                return self_->mail(core::execute_task_atom_v)
                    .delegate(unit.simulation_unit_actor_);
            },
            [this](core::task_finished_atom, TaskId task_id) {
                UnitBinding& unit = units_[graph_->tasks_[task_id].unit_id_];
                if (unit.active_task_index_ == task_id) {
                    unit.deadline_.dispose();
                }
            },
            [this](core::task_timeout_atom, TaskId task_id) {
                // The timer can already be in the mailbox when execution finishes.
                const SimulationUnitId unit_id = graph_->tasks_[task_id].unit_id_;
                const UnitBinding& unit = units_[unit_id];
                if (unit.active_task_index_ == task_id && unit.deadline_) {
                    shutdown_unit(unit_id, "request_timeout");
                }
            },
            // A whole-job deadline is final; it does not invoke controller policy
            [this](core::job_timeout_atom) {
                if (finishing_) {
                    return;
                }
                for (std::size_t task_index = 0; task_index < graph_->tasks_.size();
                     ++task_index) {
                    if (!graph_->task_records_[task_index]) {
                        record_task(task_index,
                                    make_failed_task_result(
                                        "configured job timeout expired", "Job timeout"));
                    }
                }
                complete_job();
            },
            // Wait for unit shutdown before reporting job completion
            [this](core::shutdown_atom) { begin_job_error_shutdown("Runtime shutdown"); }};
}

} // namespace miaow

namespace miaow::core {

// Shared orchestrator actor that handles job submission and completion delivery
Orchestrator::Orchestrator(caf::event_based_actor* self, RuntimeOptions runtime_options,
                           std::string run_directory, caf::actor process_manager,
                           bool multiple_processes, std::atomic<JobId>* next_job_id,
                           std::mutex* pending_results_mutex, PendingJobs* pending_jobs,
                           PendingWorkflows* pending_workflows)
    : self_(self), runtime_options_(std::move(runtime_options)),
      run_directory_(std::move(run_directory)),
      process_manager_(std::move(process_manager)), multiple_processes_(multiple_processes),
      next_job_id_(next_job_id), pending_results_mutex_(pending_results_mutex),
      pending_jobs_(pending_jobs), pending_workflows_(pending_workflows) {}

// Fill available capacity in request order.
void Orchestrator::grant_worker_slots() {
    const std::optional<std::size_t> worker_limit = runtime_options_.max_total_workers();
    while (worker_limit && granted_worker_slots_ < *worker_limit &&
           !worker_slot_requests_.empty()) {
        ActiveJob& job = active_jobs_.at(worker_slot_requests_.front());
        worker_slot_requests_.pop_front();
        // Charge the reservation before sending it so grants in transit count too.
        ++granted_worker_slots_;
        ++job.granted_worker_slots_;
        // orchestrator_actor -> job_actor: one shared worker slot is reserved
        caf::anon_mail(grant_worker_slot_atom_v).send(job.job_actor_);
    }
}

// Retire the job's slot accounting and give the freed capacity to waiting jobs.
void Orchestrator::forget_job(JobId job_id) {
    const auto job = active_jobs_.find(job_id);
    // A job can finish with a request still queued or a grant still in transit.
    std::erase(worker_slot_requests_, job_id);
    granted_worker_slots_ -= job->second.granted_worker_slots_;
    active_jobs_.erase(job);
    grant_worker_slots();
}

// Standalone jobs and workflow children use one launch and completion path. The
// completion callback selects the recipient after the orchestrator retires the job.
void Orchestrator::start_job(JobId job_id, std::shared_ptr<Job> prepared_job,
                             std::function<void(caf::expected<JobRecord>)> complete) {
    const caf::actor orchestrator_actor = caf::actor_cast<caf::actor>(self_);
    const caf::actor job_actor =
        self_->spawn(caf::actor_from_state<Job>, run_directory_, job_id,
                     std::move(prepared_job), runtime_options_, orchestrator_actor,
                     process_manager_, multiple_processes_);
    active_jobs_.emplace(job_id, ActiveJob{job_actor});

    // orchestrator_actor -> job_actor: run until the job has drained its units
    self_->mail(caf::get_atom_v)
        .request(job_actor, caf::infinite)
        .then(
            [this, job_id, complete](JobRecord record) {
                forget_job(job_id);
                complete(std::move(record));
            },
            [this, job_id, job_actor, complete](const caf::error& error) {
                // orchestrator_actor -> job_actor: stop after a request error
                caf::anon_mail(shutdown_atom_v).send(job_actor);
                forget_job(job_id);
                complete(error);
            });
}

void Orchestrator::finish_application_job(JobId job_id, caf::expected<JobRecord> result) {
    // Take the caller's promise under the mutex, then deliver outside the lock.
    std::promise<JobRecord> promise;
    {
        std::lock_guard<std::mutex> lock(*pending_results_mutex_);
        const auto pending = pending_jobs_->find(job_id);
        if (pending == pending_jobs_->end()) {
            return;
        }
        promise = std::move(pending->second);
        pending_jobs_->erase(pending);
    }

    if (result) {
        promise.set_value(std::move(*result));
    } else {
        promise.set_exception(std::make_exception_ptr(
            std::runtime_error("Job actor error: " + caf::to_string(result.error()))));
    }
}

void Orchestrator::start_workflow(
    std::shared_ptr<WorkflowSubmission> submission,
    std::optional<WorkflowRequestId> application_request_id,
    caf::typed_response_promise<WorkflowRecord> parent_result) {
    // Every workflow uses the same orchestrator, regardless of who submitted it.
    const caf::actor workflow_actor =
        self_->spawn(caf::actor_from_state<Workflow>, caf::actor_cast<caf::actor>(self_),
                     std::move(submission->controller_));
    const caf::actor_id workflow_id = workflow_actor.id();
    active_workflows_.emplace(workflow_id,
                              ActiveWorkflow{workflow_actor, application_request_id,
                                             std::move(parent_result)});

    // orchestrator_actor -> workflow_actor: start policy and await its final result
    self_->mail(caf::get_atom_v)
        .request(workflow_actor, caf::infinite)
        .then(
            [this, workflow_id](WorkflowRecord record) {
                finish_workflow(workflow_id, std::move(record));
            },
            [this, workflow_id](const caf::error& error) {
                finish_workflow(workflow_id, error);
            });
}

void Orchestrator::finish_workflow(caf::actor_id workflow_id,
                                   caf::expected<WorkflowRecord> result) {
    // Remove the finished workflow before waking its parent or application caller.
    auto entry = active_workflows_.extract(workflow_id);
    ActiveWorkflow& workflow = entry.mapped();
    if (workflow.application_request_id_) {
        // Completion and shutdown take exclusive ownership under the same mutex
        std::promise<WorkflowRecord> promise;
        {
            std::lock_guard<std::mutex> lock(*pending_results_mutex_);
            const auto pending =
                pending_workflows_->find(*workflow.application_request_id_);
            if (pending == pending_workflows_->end()) {
                return;
            }
            promise = std::move(pending->second);
            pending_workflows_->erase(pending);
        }
        if (result) {
            promise.set_value(std::move(*result));
        } else {
            promise.set_exception(std::make_exception_ptr(std::runtime_error(
                "Workflow actor error: " + caf::to_string(result.error()))));
        }
    } else {
        // orchestrator_actor -> workflow_actor: deliver the child workflow's result
        workflow.parent_result_.deliver(std::move(result));
    }
}

caf::behavior Orchestrator::make_behavior() {
    return {// Runtime -> orchestrator_actor: submit one job
            [this](caf::get_atom, JobId job_id, std::shared_ptr<miaow::Job> prepared_job) {
                start_job(job_id, std::move(prepared_job),
                          [this, job_id](caf::expected<JobRecord> result) {
                              finish_application_job(job_id, std::move(result));
                          });
            },
            // Runtime -> orchestrator_actor: submit a workflow with an application future
            [this](caf::get_atom, WorkflowRequestId request_id,
                   std::shared_ptr<WorkflowSubmission> submission) {
                start_workflow(std::move(submission), request_id);
            },
            // Save the parent request while the child job runs. Its JobId comes from
            // the same counter as standalone jobs, independent of the parent's child ID.
            [this](submit_child_atom,
                   std::shared_ptr<Job> prepared_job) -> caf::result<JobRecord> {
                const JobId job_id = next_job_id_->fetch_add(1, std::memory_order_relaxed);
                auto response = self_->make_response_promise<JobRecord>();
                start_job(job_id, std::move(prepared_job),
                          [response](caf::expected<JobRecord> result) mutable {
                              // orchestrator_actor -> workflow_actor: deliver the child job
                              // result
                              response.deliver(std::move(result));
                          });
                return response;
            },
            // A child workflow can itself submit either kind of child through this actor.
            [this](submit_child_atom, std::shared_ptr<WorkflowSubmission> submission)
                -> caf::result<WorkflowRecord> {
                auto response = self_->make_response_promise<WorkflowRecord>();
                start_workflow(std::move(submission), std::nullopt, response);
                return response;
            },
            // Queue requests from active jobs.
            [this](request_worker_slot_atom, JobId job_id) {
                if (active_jobs_.contains(job_id)) {
                    worker_slot_requests_.push_back(job_id);
                    grant_worker_slots();
                }
            },
            // Make returned capacity available to waiting jobs.
            [this](return_worker_slot_atom, JobId job_id) {
                const auto job = active_jobs_.find(job_id);
                // Completion may already have reclaimed this job's remaining grants.
                if (job != active_jobs_.end()) {
                    --job->second.granted_worker_slots_;
                    --granted_worker_slots_;
                    grant_worker_slots();
                }
            },
            // Runtime -> orchestrator_actor: stop workflows, jobs, and child registration
            [this](shutdown_atom) {
                // Stop policy at every depth. Child completions need not travel back
                // through this actor once runtime shutdown begins.
                for (auto& entry : active_workflows_) {
                    ActiveWorkflow& workflow = entry.second;
                    // orchestrator_actor -> workflow_actor: stop this controller
                    caf::anon_mail(shutdown_atom_v).urgent().send(workflow.workflow_actor_);
                }
                for (const auto& entry : active_jobs_) {
                    // orchestrator_actor -> job_actor: stop one active job
                    caf::anon_mail(shutdown_atom_v).urgent().send(entry.second.job_actor_);
                }
                self_->quit();
            }};
}

} // namespace miaow::core
