#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "distributed.hpp"
#include "internal.hpp"

namespace miaow {

namespace {

bool is_receiver_down_or_broken_promise(const caf::error& error) {
    return error == caf::sec::request_receiver_down || error == caf::sec::broken_promise;
}

} // namespace

// Release execution resources while retaining the unit's identity
void Job::shutdown_unit(std::size_t unit_index) {
    UnitBinding& unit = units_[unit_index];
    unit.state_ = UnitState::stopping;
    if (unit.simulation_unit_actor_) {
        caf::anon_mail(core::shutdown_atom_v).urgent().send(unit.simulation_unit_actor_);
    }
}

void Job::shutdown_units() {
    for (std::size_t index = 0; index < units_.size(); ++index) {
        shutdown_unit(index);
    }
}

// Prepare tasks appended by the caller or controller before dispatch
void Job::prepare_tasks(std::size_t first_task_index) {
    if (first_task_index >= tasks_.size()) {
        return;
    }
    const bool needs_dependency_failure_check = needs_dependency_failure_check_;
    for (std::size_t index = first_task_index; index < tasks_.size(); ++index) {
        if (!record_dependency_failure(index)) {
            pending_task_indices_.push_back(index);
        }
    }

    // Earlier queued tasks cannot depend on newly appended tasks
    needs_dependency_failure_check_ = needs_dependency_failure_check;
}

void Job::fail(std::string reason) {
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

    // All units have stopped, so this job's empty log directory can be removed safely
    if (!run_directory_.empty()) {
        std::error_code ignored_error;
        std::filesystem::remove(std::filesystem::path(run_directory_) / "logs" /
                                    ("job_" + std::to_string(job_id_)),
                                ignored_error);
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
            JobRecord record{job_id_, std::move(task_records_), std::move(task_timings_),
                             run_time, std::move(output)};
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
    if (task_records_.at(task_index)) {
        return;
    }

    // Once this consumer succeeds or fails, it cannot issue another fetch. If it
    // held the last reference to an explicitly released value, the producer can
    // erase its snapshot even when the consumer failed before execution.
    for (const auto& [argument, producer] : tasks_[task_index].output_references_) {
        const auto found = unfinished_output_references_.find(producer);
        if (--found->second == 0) {
            unfinished_output_references_.erase(found);
            if (task_data_released_[producer]) {
                release_producer_output(producer);
            }
        }
    }
    task_timings_[task_index].completion_offset_ns_ =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - job_start_time_)
            .count();
    if (tasks_[task_index].deliver_output_to_job_) {
        collected_outputs_.emplace(task_index, std::move(task_result.output_));
    }
    task_records_[task_index] = std::move(task_result.record_);
    unprocessed_finished_task_ids_.push_back(static_cast<TaskId>(task_index));
    if (task_records_[task_index]->status_ == TaskStatus::failed) {
        needs_dependency_failure_check_ = true;
    }
}

void Job::release_producer_output(TaskId producer) {
    const caf::actor& actor = units_[tasks_[producer].unit_id_].simulation_unit_actor_;
    if (actor) {
        self_->mail(core::release_output_atom_v, producer).send(actor);
    }
}

// Record blocked tasks in submission order to propagate dependency failures
bool Job::record_dependency_failure(std::size_t task_index) {
    for (TaskId dependency : tasks_[task_index].dependencies_) {
        const std::optional<TaskRecord>& result = task_records_[dependency];
        if (result && result->status_ == TaskStatus::failed) {
            record_task(task_index,
                        make_failed_task_result("prerequisite task " +
                                                    std::to_string(dependency) + " failed",
                                                "Dependency error"));
            return true;
        }
    }
    for (const auto& reference : tasks_[task_index].output_references_) {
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
    std::erase_if(deferred_releases_, [this](const auto& release) {
        const auto& [producer, consumers] = release;

        // Release the producer's data only if it is finished and all consumers have
        // finished processing it.
        if (!task_records_.at(producer).has_value()) {
            return false;
        }

        for (TaskId consumer : consumers) {
            if (!task_records_.at(consumer).has_value()) {
                return false;
            }
        }

        release_task_data(producer);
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
    pending_unit_failures_.push_back(
        UnitFailure{static_cast<SimulationUnitId>(unit_index), reason});
    if (unit.active_task_index_) {
        record_task(*unit.active_task_index_,
                    make_failed_task_result(reason, "Unit failure"));
    }
    std::erase_if(pending_task_indices_, [this, unit_index,
                                          &reason](std::size_t task_index) {
        if (tasks_[task_index].unit_id_ != unit_index) {
            return false;
        }
        record_task(task_index, make_failed_task_result(reason, "Unit failure"));
        return true;
    });
    if (unit.simulation_unit_actor_) {
        caf::anon_mail(core::shutdown_atom_v).urgent().send(unit.simulation_unit_actor_);
    }
}

void Job::unit_terminated(std::size_t unit_index, const caf::error& reason) {
    UnitBinding& unit = units_[unit_index];
    fail_unit(unit_index, "simulation unit terminated: " + caf::to_string(reason));
    // A timed-out task keeps its slot while the unit finishes shutting down.
    if (unit.active_task_index_) {
        unit.active_task_index_.reset();
        --active_task_count_;
        return_worker_slot();
    }
    unit.simulation_unit_actor_ = caf::actor{};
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
            !unprocessed_finished_task_ids_.empty() || !pending_unit_failures_.empty();
        if (!has_updates || (job_controller_->task_generation_policy() ==
                                 TaskGenerationPolicy::batch_synchronous &&
                             !batch_finished)) {
            break;
        }
        try {
            const std::size_t first_task_index = tasks_.size();
            job_controller_->callback(*this, unprocessed_finished_task_ids_,
                                      pending_unit_failures_);
            unprocessed_finished_task_ids_.clear();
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
                             return tasks_[task_index].unit_id_ == index;
                         }) &&
            std::none_of(unfinished_output_references_.begin(),
                         unfinished_output_references_.end(),
                         [this, index](const auto& entry) {
                             return tasks_[entry.first].unit_id_ == index;
                         })) {
            shutdown_unit(index);
        }
    }
    dispatch_tasks();
}

void Job::complete_task(std::size_t unit_index, std::size_t task_index,
                        TaskResult task_result) {
    if (units_[unit_index].active_task_index_ != task_index || task_records_[task_index]) {
        return;
    }
    record_task(task_index, std::move(task_result));
    units_[unit_index].active_task_index_.reset();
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
            const Task& task = tasks_[*pending];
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
                                return task_records_[prerequisite].has_value();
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
        const std::size_t unit_index = tasks_[task_index].unit_id_;

        UnitBinding& unit = units_[unit_index];
        if (unit.process_rank_ && *unit.process_rank_ >= process_count_) {
            begin_job_error_shutdown("invalid process rank " +
                                     std::to_string(*unit.process_rank_));
            return;
        }

        // Remove the selected task from the queue and occupy one task slot
        unit.active_task_index_ = task_index;
        pending_task_indices_.erase(pending);
        // Any shared reservation now belongs to the dispatched task.
        worker_slot_granted_ = false;
        ++active_task_count_;
        --idle_unit_count;

        if (unit.simulation_unit_actor_) {
            send_task(task_index);
            continue;
        }

        // Start the unit actor when its first task is dispatched
        const std::string log_directory =
            run_directory_.empty() ? std::string{}
                                   : (std::filesystem::path(run_directory_) / "logs" /
                                      ("job_" + std::to_string(job_id_)))
                                         .string();
        if (process_count_ > 1) {
            // Reserve the task slot while the selected process starts the actor.
            self_
                ->mail(caf::spawn_atom_v, unit.process_rank_, unit.task_executor_id_,
                       log_directory)
                .request(orchestrator_actor_, caf::infinite)
                .then(
                    [this, unit_index, task_index](ProcessRank rank,
                                                   caf::actor simulation_unit_actor) {
                        units_[unit_index].process_rank_ = rank;
                        activate_unit(task_index, std::move(simulation_unit_actor));
                    },
                    [this, unit_index](const caf::error& error) {
                        unit_terminated(unit_index, error);
                    });
            continue;
        }
        caf::actor simulation_unit_actor =
            self_->spawn(caf::actor_from_state<SimulationUnit>, unit.task_executor_id_,
                         task_executor_registry_, subprocess_registration_actor_,
                         subprocess_registration_port_,
                         runtime_options_.task_request_timeout_,
                         runtime_options_.subprocess_shutdown_grace_period_, log_directory);
        activate_unit(task_index, std::move(simulation_unit_actor));
    }

    // After dispatch, no active tasks implies no queued work remains
    if (active_task_count_ == 0) {
        complete_job();
    }
}

void Job::activate_unit(std::size_t task_index, caf::actor simulation_unit_actor) {
    const std::size_t unit_index = tasks_[task_index].unit_id_;
    self_->monitor(simulation_unit_actor, [this, unit_index](const caf::error& reason) {
        unit_terminated(unit_index, reason);
    });
    units_[unit_index].simulation_unit_actor_ = std::move(simulation_unit_actor);
    if (finishing_) {
        shutdown_unit(unit_index);
        return;
    }
    send_task(task_index);
}

void Job::send_task(std::size_t task_index) {
    const Task& task = tasks_[task_index];
    const std::size_t unit_index = task.unit_id_;

    // Units on the same rank or communicating with rank zero already have a route.
    if (process_count_ > 1) {
        const ProcessRank consumer = *units_[unit_index].process_rank_;
        for (const auto& [argument, producer] : task.output_references_) {
            const ProcessRank source = *units_[tasks_[producer].unit_id_].process_rank_;
            const std::pair<ProcessRank, ProcessRank> peers = std::minmax(source, consumer);
            if (peers.first == 0 || source == consumer ||
                connected_peers_.contains(peers)) {
                continue;
            }
            // Resume dispatch after both ranks have established the direct route.
            self_->mail(caf::connect_atom_v, peers.first, peers.second)
                .request(orchestrator_actor_, caf::infinite)
                .then(
                    [this, task_index, peers](caf::pong_atom) {
                        connected_peers_.insert(peers);
                        if (!finishing_ && !task_records_[task_index]) {
                            send_task(task_index);
                        }
                    },
                    [this, unit_index, task_index](const caf::error& error) {
                        complete_task(unit_index, task_index,
                                      make_failed_task_result(caf::to_string(error),
                                                              "Peer connection error"));
                    });
            return;
        }
    }

    // Send producer addresses so the consumer can fetch each output from its owner.
    Task execution_task{task.unit_id_, task.operation_, task.args_};
    execution_task.task_output_dir_ = task.task_output_dir_;
    std::vector<std::tuple<std::size_t, TaskId, caf::actor>> inputs;
    for (const auto& [consumer_argument_index, producer] : task.output_references_) {
        // CAF cannot deserialize null placeholders in argument lists. The consumer
        // replaces this value with the producer's output before execution.
        execution_task.args_[consumer_argument_index] = false;
        const UnitBinding& owner = units_[tasks_[producer].unit_id_];
        inputs.emplace_back(consumer_argument_index, producer,
                            owner.simulation_unit_actor_);
    }

    // The job deadline covers input retrieval. The unit starts the task timeout
    // once the arguments are ready and it can call the executor.
    task_timings_[task_index].dispatch_offset_ns_ =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - job_start_time_)
            .count();
    self_
        ->mail(caf::get_atom_v, static_cast<TaskId>(task_index), std::move(execution_task),
               std::move(inputs), task.deliver_output_to_job_)
        .request(units_[unit_index].simulation_unit_actor_, caf::infinite)
        .then(
            [this, unit_index, task_index](TaskResult result) {
                complete_task(unit_index, task_index, std::move(result));
            },
            [this, unit_index, task_index](const caf::error& error) {
                if (finishing_ || task_records_[task_index]) {
                    return;
                }
                if (is_receiver_down_or_broken_promise(error)) {
                    // A unit can stop before replying to the job. Its termination
                    // monitor reports the cause and fails the unit's queued work.
                    return;
                }
                if (error == caf::sec::request_timeout) {
                    fail_unit(unit_index, caf::to_string(error));
                    advance();
                } else {
                    complete_task(unit_index, task_index,
                                  make_failed_task_result(caf::to_string(error),
                                                          "CAF error"));
                }
            });
}

SimulationUnit::~SimulationUnit() {
    native_task_timeout_.dispose();
}
SimulationUnit::SimulationUnit(SimulationUnit&&) noexcept = default;
SimulationUnit& SimulationUnit::operator=(SimulationUnit&&) noexcept = default;

SimulationUnit::SimulationUnit(
    caf::event_based_actor* self, TaskExecutorId executor_id,
    std::shared_ptr<const TaskExecutorRegistry> task_executor_registry,
    caf::actor subprocess_registration_actor, std::uint16_t subprocess_registration_port,
    std::chrono::milliseconds task_request_timeout,
    std::chrono::milliseconds subprocess_shutdown_grace_period, std::string log_directory,
    caf::actor job_actor)
    : task_executor_registry_(std::move(task_executor_registry)),
      subprocess_state_(std::make_unique<core::SubprocessState>(
          self, std::move(subprocess_registration_actor), subprocess_registration_port,
          task_request_timeout, subprocess_shutdown_grace_period,
          std::move(log_directory))),
      task_executor_id_(executor_id), self_(self),
      task_request_timeout_(task_request_timeout) {
    // A remote job may disappear before it can send a shutdown request.
    if (job_actor) {
        self_->monitor(job_actor, [self](const caf::error&) {
            self->mail(core::shutdown_atom_v).urgent().send(self);
        });
    }
}

void SimulationUnit::fetch_inputs(
    TaskId task_id, Task task,
    std::vector<std::tuple<std::size_t, TaskId, caf::actor>> inputs,
    bool deliver_output_to_job, caf::typed_response_promise<TaskResult> reply) {
    // Resolve same-unit inputs from our own snapshots. Waiting asynchronously for a
    // different producer keeps this mailbox free to serve its requests in turn.
    while (!inputs.empty()) {
        auto [consumer_argument_index, producer, owner] = std::move(inputs.back());
        inputs.pop_back();
        if (owner == self_) {
            task.args_[consumer_argument_index] = task_outputs_.at(producer);
            continue;
        }
        if (!owner) {
            reply.deliver(make_failed_task_result("producer of task " +
                                                      std::to_string(producer) +
                                                      " is unavailable",
                                                  "Dependency error"));
            return;
        }
        self_->mail(core::fetch_output_atom_v, producer)
            .request(owner, caf::infinite)
            .then(
                [this, task_id, task = std::move(task), inputs = std::move(inputs),
                 consumer_argument_index, deliver_output_to_job,
                 reply](std::optional<caf::config_value> value) mutable {
                    task.args_[consumer_argument_index] =
                        std::move(value).value_or(caf::config_value{});
                    fetch_inputs(task_id, std::move(task), std::move(inputs),
                                 deliver_output_to_job, reply);
                },
                [producer, reply](const caf::error& error) mutable {
                    reply.deliver(make_failed_task_result("fetching output of task " +
                                                              std::to_string(producer) +
                                                              ": " + caf::to_string(error),
                                                          "Dependency error"));
                });
        return;
    }

    execute_task(task_id, std::move(task), deliver_output_to_job, reply);
}

void SimulationUnit::execute_task(TaskId task_id, Task task, bool deliver_output_to_job,
                                  caf::typed_response_promise<TaskResult> reply) {
    // The original dispatch came from the job. The self-request below has this unit
    // as its sender, so pass the job address along for native timeout delivery.
    const caf::actor job_actor = caf::actor_cast<caf::actor>(reply.source());
    // A subprocess executor answers the current CAF request after its child replies.
    // Give execution its own request so that answer returns here. We must store the
    // snapshot before telling the job it can dispatch consumers of this task.
    self_->mail(core::execute_task_atom_v, task_id, std::move(task), job_actor)
        .request(caf::actor_cast<caf::actor>(self_), caf::infinite)
        .then(
            [this, task_id, deliver_output_to_job, reply](TaskResult result) mutable {
                // Storing a large output can take time after the executor has replied.
                native_task_timeout_.dispose();
                caf::config_value& snapshot = task_outputs_[task_id];
                if (deliver_output_to_job) {
                    snapshot = result.output_;
                } else {
                    snapshot = std::exchange(result.output_, caf::config_value{});
                }
                reply.deliver(std::move(result));
            },
            [this, reply](const caf::error& error) mutable {
                native_task_timeout_.dispose();
                // An executor can forward request_receiver_down if an actor it asked
                // for data stops before replying. Dropping a pending response promise
                // produces broken_promise. While the unit has its executor, either
                // error fails only this task. Shutdown clears the executor, and the
                // job's monitor then handles the unit's termination.
                if (task_executor_ && is_receiver_down_or_broken_promise(error)) {
                    reply.deliver(
                        make_failed_task_result(caf::to_string(error), "CAF error"));
                } else {
                    reply.deliver(error);
                }
            });
}

caf::behavior SimulationUnit::make_behavior() {
    task_executor_ =
        task_executor_registry_->make_executor(task_executor_id_, *subprocess_state_);
    if (!task_executor_) {
        throw std::runtime_error("unknown TaskExecutorId: " +
                                 std::to_string(task_executor_id_));
    }
    return {
        [this](caf::get_atom, TaskId task_id, Task task,
               std::vector<std::tuple<std::size_t, TaskId, caf::actor>> inputs,
               bool deliver_output_to_job) {
            auto reply = self_->make_response_promise<TaskResult>();
            fetch_inputs(task_id, std::move(task), std::move(inputs), deliver_output_to_job,
                         reply);
            return reply;
        },
        [this](core::fetch_output_atom,
               TaskId producer) -> caf::result<std::optional<caf::config_value>> {
            const auto found = task_outputs_.find(producer);
            if (found == task_outputs_.end()) {
                return caf::make_error(caf::sec::invalid_argument,
                                       "task output unavailable");
            }
            // CAF cannot decode a bare null config_value across processes.
            if (found->second == caf::config_value{}) {
                return std::optional<caf::config_value>{};
            }
            return std::optional<caf::config_value>{found->second};
        },
        [this](core::release_output_atom, TaskId producer) {
            task_outputs_.erase(producer);
        },
        // Subprocess execution defers the response; execution exceptions fail the operation
        [this](core::execute_task_atom, TaskId task_id, const Task& task,
               const caf::actor& job_actor) -> caf::result<TaskResult> {
            try {
                // Urgent shutdown can release the executor while this request is queued.
                if (!task_executor_) {
                    return caf::sec::request_receiver_down;
                }
                if (!task_executor_registry_->is_subprocess(task_executor_id_)) {
                    // Schedule expiry directly in the job's mailbox. The clock runs
                    // even if execute() blocks this unit or the job is in a callback.
                    native_task_timeout_ =
                        self_->mail(core::native_task_timeout_atom_v, task_id)
                            .delay(task_request_timeout_)
                            .send(job_actor);
                }
                return task_executor_->execute(task);
            } catch (const std::exception& exception) {
                return make_failed_task_result(exception.what());
            } catch (...) {
                return make_failed_task_result("unknown TaskExecutor exception");
            }
        },
        // Accept the current launch's child handle and send the task held during startup
        [this](core::register_subprocess_worker_atom, core::SubprocessLaunchId launch_id,
               const caf::actor& subprocess_worker_actor) {
            subprocess_state_->accept_registration(launch_id, subprocess_worker_actor);
        },
        // Enforce registration timing; ignore this deadline once startup has ended
        [this](core::subprocess_startup_timeout_atom, core::SubprocessLaunchId launch_id) {
            subprocess_state_->expire_startup(launch_id);
        },
        // Poll without blocking a scheduler thread until the child is reaped
        [this](core::poll_subprocess_exit_atom, core::SubprocessLaunchId launch_id) {
            subprocess_state_->poll_for_subprocess_exit(launch_id);
        },
        // Release the executor, then finish pending launch or child cleanup before quitting
        [this](core::shutdown_atom) {
            task_executor_.reset();
            subprocess_state_->shutdown();
        }};
}

// CAF adopts the caller's Job as its state and supplies execution context
Job::Job(caf::event_based_actor* self, std::string run_directory, JobId job_id,
         std::shared_ptr<Job> job, RuntimeOptions runtime_options,
         std::shared_ptr<const TaskExecutorRegistry> task_executor_registry,
         caf::actor orchestrator_actor, caf::actor subprocess_registration_actor,
         std::uint16_t subprocess_registration_port, std::size_t process_count)
    : Job(std::move(*job)) {
    self_ = self;
    run_directory_ = std::move(run_directory);
    job_id_ = job_id;
    runtime_options_ = std::move(runtime_options);
    // Standalone jobs and workflow children inherit the same runtime default.
    max_workers_ = max_workers_.value_or(runtime_options_.max_workers());
    task_executor_registry_ = std::move(task_executor_registry);
    orchestrator_actor_ = std::move(orchestrator_actor);
    subprocess_registration_actor_ = std::move(subprocess_registration_actor);
    subprocess_registration_port_ = subprocess_registration_port;
    process_count_ = process_count;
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
                    job_controller_->initialize(*this);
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
            [this](core::native_task_timeout_atom, TaskId task_id) {
                // A timeout already in the mailbox can outlive its task. Each new
                // task on this unit gets its own deadline.
                if (!finishing_ && !task_records_[task_id]) {
                    fail_unit(tasks_[task_id].unit_id_,
                              caf::to_string(caf::make_error(caf::sec::request_timeout)));
                    advance();
                }
            },
            // A whole-job deadline is final; it does not invoke controller policy
            [this](core::job_timeout_atom) {
                if (finishing_) {
                    return;
                }
                for (std::size_t task_index = 0; task_index < tasks_.size(); ++task_index) {
                    if (!task_records_[task_index]) {
                        record_task(task_index,
                                    make_failed_task_result(
                                        "configured job timeout expired", "Job timeout"));
                    }
                }
                complete_job();
            },
            // Runtime shutdown also waits for running handlers and subprocess reaping
            [this](core::shutdown_atom) { begin_job_error_shutdown("Runtime shutdown"); }};
}

} // namespace miaow

namespace miaow::core {

// Shared orchestrator actor that handles job submission and completion delivery
Orchestrator::Orchestrator(
    caf::event_based_actor* self, RuntimeOptions runtime_options, std::string run_directory,
    std::shared_ptr<const TaskExecutorRegistry> task_executor_registry,
    caf::actor subprocess_registration_actor, std::uint16_t subprocess_registration_port,
    const DistributedRuntime* distributed, std::atomic<JobId>* next_job_id,
    std::mutex* pending_results_mutex, PendingJobs* pending_jobs,
    PendingWorkflows* pending_workflows)
    : self_(self), runtime_options_(std::move(runtime_options)),
      run_directory_(std::move(run_directory)),
      task_executor_registry_(std::move(task_executor_registry)),
      subprocess_registration_actor_(std::move(subprocess_registration_actor)),
      subprocess_registration_port_(subprocess_registration_port),
      distributed_(distributed), next_job_id_(next_job_id),
      pending_results_mutex_(pending_results_mutex), pending_jobs_(pending_jobs),
      pending_workflows_(pending_workflows) {}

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
                     std::move(prepared_job), runtime_options_, task_executor_registry_,
                     orchestrator_actor, subprocess_registration_actor_,
                     subprocess_registration_port_, distributed_->process_count());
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
            // Select once per unit across all jobs. Explicit placement leaves the
            // next automatic assignment unchanged.
            [this](caf::spawn_atom, std::optional<ProcessRank> requested,
                   TaskExecutorId executor_id, std::string log_directory) {
                const ProcessRank rank = requested.value_or(next_process_rank_);
                if (!requested) {
                    next_process_rank_ = (rank + 1) % distributed_->process_count();
                }
                return self_->mail(caf::spawn_atom_v, executor_id, std::move(log_directory))
                    .delegate(distributed_->process_manager_actors_[rank]);
            },
            // Only the lower rank opens the socket, regardless of transfer direction.
            [this](caf::connect_atom, ProcessRank lower, ProcessRank higher) {
                const auto& [host, port] = distributed_->endpoints_[higher];
                return self_->mail(caf::connect_atom_v, host, port)
                    .delegate(distributed_->process_manager_actors_[lower]);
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
                // orchestrator_actor -> subprocess_registration_actor: stop registration
                caf::anon_send_exit(subprocess_registration_actor_,
                                    caf::exit_reason::user_shutdown);
                self_->quit();
            }};
}

} // namespace miaow::core
