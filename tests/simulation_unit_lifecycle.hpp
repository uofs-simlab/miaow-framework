#pragma once

// Exercise unit removal and replacement through the public Job and controller APIs
// Removal drains accepted operations, rejects new work, and preserves other unit IDs
// Constructor failure reports active and queued tasks once and permits a new unit
// Callback groups distinguish asynchronous delivery from complete batch delivery
// JSON cases select the scenario, callback policy, and one or two worker slots
// Controller output records lifecycle observations alongside task results
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

#include <signal.h>
#include <sys/file.h>

#include "miaow.hpp"
#include "task_output_observer.hpp"
#include <nlohmann/json.hpp>

namespace miaow::tests::unit_lifecycle {

// Successive values identify retained executor state separately for each unit
class CounterTaskExecutor final : public miaow::TaskExecutor {
  public:
    // Optionally fail at first activation, before the unit executes any operation
    explicit CounterTaskExecutor(bool fail_on_construction) {
        if (fail_on_construction) {
            throw std::runtime_error("intentional executor construction failure");
        }
    }

    // Each unit returns 1, 2, ...; a replacement must start its own sequence at 1
    caf::result<miaow::TaskResult> execute(const miaow::Task& task) override {
        if (task.operation_ == "fail") {
            return miaow::make_failed_task_result("intentional task failure");
        }
        if (task.operation_ == "report_receiver_down") {
            // Simulate forwarding the error from a request whose recipient stopped
            // before replying. The simulation unit itself is still running.
            return caf::sec::request_receiver_down;
        }
        if (task.operation_ == "sum") {
            const std::int64_t sum = caf::get<std::int64_t>(task.args_.at(0)) +
                                     caf::get<std::int64_t>(task.args_.at(1));
            return miaow::TaskResult{miaow::TaskStatus::succeeded, "inputs summed",
                                     caf::config_value{sum}};
        }
        return miaow::TaskResult{miaow::TaskStatus::succeeded, "counter incremented",
                                 caf::config_value{++value_}};
    }

  private:
    std::int64_t value_{0};
};

// Check whether task admission reports std::invalid_argument
inline bool rejects_new_task(miaow::Job& job, miaow::Task task) {
    try {
        job.add_task(std::move(task));
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

// Preserve callback boundaries and failure counts independently of final task records
inline caf::config_value
describe_callback(std::span<const miaow::TaskHandle> completed_tasks,
                  std::span<const miaow::UnitFailure> failed_units) {
    // Copy the observations while the borrowed callback spans are valid
    caf::config_value::list task_ids;
    for (const miaow::TaskHandle& completed_task : completed_tasks) {
        task_ids.emplace_back(static_cast<std::int64_t>(completed_task.id()));
    }
    caf::config_value::dictionary observation{
        {"task_ids", caf::config_value{std::move(task_ids)}},
        {"unit_failure_count",
         caf::config_value{static_cast<std::int64_t>(failed_units.size())}}};
    return caf::config_value{std::move(observation)};
}

// Join results, overtake blocked work, and recover after dependency failure
class DependencyController final : public miaow::JobController {
  public:
    DependencyController(miaow::TaskExecutorId executor, miaow::TaskGenerationPolicy policy)
        : JobController(policy), executor_(executor) {}

    void initialize(miaow::Job& job) override {
        first_ = job.add_unit("first", executor_);
        second_ = job.add_unit("second", executor_);
        const miaow::UnitHandle independent = job.add_unit("independent", executor_);
        const miaow::TaskHandle root = job.add_task(first_, "increment");

        // Forward dependencies and invalid output references fail before admission
        const auto require_rejection = [&job](miaow::Task task) {
            if (!rejects_new_task(job, std::move(task))) {
                throw std::runtime_error("invalid task dependency was accepted");
            }
        };
        miaow::Task future_dependency{first_, "increment"};
        future_dependency.dependencies_.push_back(root.id() + 1);
        require_rejection(std::move(future_dependency));
        miaow::Task future_output{second_, "sum", root.output(), 9};
        future_output.output_references_.at(0) = root.id() + 1;
        require_rejection(std::move(future_output));
        miaow::Task invalid_argument{second_, "sum", root.output(), 9};
        invalid_argument.args_.clear();
        require_rejection(std::move(invalid_argument));

        const miaow::TaskHandle forwarded = job.add_task(second_, "sum", root.output(), 9);
        const miaow::TaskHandle second_increment =
            job.add_task(first_, forwarded, "increment");
        third_increment_ = job.add_task(first_, "increment");
        join_ = job.add_task(second_, "sum", forwarded.output(), second_increment.output());
        const miaow::TaskHandle failure = job.add_task(first_, join_, "fail");
        const miaow::TaskHandle blocked = job.add_task(second_, "sum", failure.output(), 0);
        terminal_ = job.add_task(first_, blocked, "increment");
        // Leave capacity for overtaking when the root enables the other unit's work
        const miaow::TaskHandle independent_increment =
            job.add_task(independent, root, "increment");
        independent_increment.request_output();
        for (const TaskHandle& task :
             {forwarded, second_increment, third_increment_, join_}) {
            task.request_output();
        }
    }

    void callback(miaow::Job& job, std::span<const miaow::TaskHandle> completed_tasks,
                  std::span<const miaow::UnitFailure> failed_units) override {
        if (!failed_units.empty()) {
            job.fail(failed_units.front().reason_);
            return;
        }
        callbacks_.push_back(describe_callback(completed_tasks, failed_units));
        for (const miaow::TaskHandle& completed_task : completed_tasks) {
            if (completed_task == terminal_) {
                const miaow::TaskHandle recovery =
                    job.add_task(first_, third_increment_, "increment");
                recovery.request_output();
                // Exercise prerequisites supplied both explicitly and through outputs.
                const miaow::TaskHandle recovery_sum =
                    job.add_task(second_, std::vector<miaow::TaskHandle>{join_, recovery},
                                 "sum", join_.output(), recovery.output());
                recovery_sum.request_output();
            }
        }
    }

    caf::config_value finalize() override {
        return caf::config_value{std::move(callbacks_)};
    }

  private:
    miaow::TaskExecutorId executor_;
    miaow::UnitHandle first_{};
    miaow::UnitHandle second_{};
    miaow::TaskHandle third_increment_{};
    miaow::TaskHandle join_{};
    miaow::TaskHandle terminal_{};
    caf::config_value::list callbacks_;
};

// Observe the producer's output in the final consumer's completion callback
class ReleaseAfterController final : public miaow::JobController {
  public:
    ReleaseAfterController(miaow::TaskHandle producer, miaow::TaskHandle final_consumer)
        : producer_(producer), final_consumer_(final_consumer) {}

    void callback(miaow::Job& job, std::span<const miaow::TaskHandle> completed_tasks,
                  std::span<const miaow::UnitFailure> failed_units) override {
        JobController::callback(job, completed_tasks, failed_units);
        if (std::find(completed_tasks.begin(), completed_tasks.end(), final_consumer_) !=
            completed_tasks.end()) {
            producer_output_ = job.output(producer_);
        }
    }

    caf::config_value finalize() override {
        return std::move(producer_output_);
    }

  private:
    miaow::TaskHandle producer_;
    miaow::TaskHandle final_consumer_;
    caf::config_value producer_output_;
};

// Keep the job running after the worker fails to launch
class SubprocessLaunchFailureController final : public miaow::JobController {
  public:
    using JobController::JobController;

    void callback(miaow::Job&, std::span<const miaow::TaskHandle>,
                  std::span<const miaow::UnitFailure>) override {}
};

// Remove a unit with accepted work still queued, and continue using the other unit
class RemovalController final : public miaow::JobController {
  public:
    // Apply either delivery policy to the same removal workload
    RemovalController(miaow::TaskExecutorId counter_executor,
                      miaow::TaskGenerationPolicy policy)
        : JobController(policy), counter_executor_(counter_executor) {}

    // Initialization precedes dispatch, so both target operations are queued at removal
    void initialize(miaow::Job& job) override {
        const miaow::UnitHandle target = job.add_unit("target", counter_executor_);
        const miaow::UnitHandle other = job.add_unit("other", counter_executor_);

        // Tasks 0 and 1 share target state; task 2 starts the other unit's own counter
        const miaow::TaskHandle first_target_increment = job.add_task(target, "increment");
        first_target_increment.request_output();
        const miaow::TaskHandle second_target_increment = job.add_task(target, "increment");
        second_target_increment.request_output();
        const miaow::TaskHandle first_other_increment = job.add_task(other, "increment");
        first_other_increment.request_output();

        // The other unit needs the final target output after the target's own work drains
        const miaow::Task sum{other, second_target_increment, "sum",
                              second_target_increment.output(), 10};
        const miaow::TaskHandle accepted_sum = job.add_task(sum);
        accepted_sum.request_output();

        // Repeated removal must be harmless and reject new work while accepted work drains
        job.remove_unit(target);
        job.remove_unit(target);
        rejected_closed_unit_ = rejects_new_task(job, {target, "increment"});
        if (!rejects_new_task(job, sum)) {
            throw std::runtime_error("output reference to a closing unit was accepted");
        }

        // Task 4 checks that the other unit ID remains usable and its counter continues
        const miaow::TaskHandle second_other_increment = job.add_task(other, "increment");
        second_other_increment.request_output();
    }

    // Record delivery groups; batch policy must report all five tasks in one callback
    void callback(miaow::Job&, std::span<const miaow::TaskHandle> completed_tasks,
                  std::span<const miaow::UnitFailure> failed_units) override {
        callbacks_.push_back(describe_callback(completed_tasks, failed_units));
    }

    // Save admission and delivery observations alongside the successful task records
    caf::config_value finalize() override {
        caf::config_value::dictionary output{{"rejected_closed_unit",
                                              caf::config_value{rejected_closed_unit_}},
                                             {"callbacks",
                                              caf::config_value{std::move(callbacks_)}}};
        return caf::config_value{std::move(output)};
    }

  private:
    miaow::TaskExecutorId counter_executor_;
    caf::config_value::list callbacks_;
    bool rejected_closed_unit_{false};
};

// Recover from construction failure with a new unit and preserve the other unit's state
class ReplacementController final : public miaow::JobController {
  public:
    // Use a failing initial executor and a working executor for independent units
    ReplacementController(miaow::TaskExecutorId counter_executor,
                          miaow::TaskExecutorId failing_executor,
                          miaow::TaskGenerationPolicy policy)
        : JobController(policy), counter_executor_(counter_executor),
          failing_executor_(failing_executor) {}

    // Queue two operations on the failing unit and one on the unit that must survive
    void initialize(miaow::Job& job) override {
        target_ = job.add_unit("target", failing_executor_);
        other_ = job.add_unit("other", counter_executor_);

        // Task 0 fails during activation; queued task 1 must fail without dispatch
        // With one worker, task 2 remains queued when the constructor failure occurs
        job.add_task(target_, "increment");
        job.add_task(target_, "increment");
        const miaow::TaskHandle other_increment = job.add_task(other_, "increment");
        other_increment.request_output();
    }

    // Recover on unit failure; batch policy groups tasks 0, 1, and 2 before replacement
    void callback(miaow::Job& job, std::span<const miaow::TaskHandle> completed_tasks,
                  std::span<const miaow::UnitFailure> failed_units) override {
        // Preserve callback delivery independently of the final task-record list
        callbacks_.push_back(describe_callback(completed_tasks, failed_units));

        // Successful asynchronous updates and the final replacement batch add no work
        if (failed_units.empty()) {
            return;
        }

        // Both failed target records must accompany the unit failure in the same callback
        failed_unit_matches_target_ = failed_units.front().unit_ == target_;
        for (const miaow::TaskHandle& completed_task : completed_tasks) {
            if (completed_task.unit() == target_ &&
                job.record(completed_task)->status_ == miaow::TaskStatus::failed) {
                ++failed_tasks_reported_with_unit_failure_;
            }
        }
        rejected_closed_unit_ = rejects_new_task(job, {target_, "increment"});

        // Reuse the label with a new unit ID while preserving the other unit's identity
        job.remove_unit(target_);
        const miaow::UnitHandle replacement = job.add_unit("target", counter_executor_);
        replacement_has_new_id_ = replacement != target_;

        // Tasks 3 and 4 start the replacement counter; task 5 continues the other counter
        // Under batch policy these three tasks form the second and final callback group
        const miaow::TaskHandle first_replacement_increment =
            job.add_task(replacement, "increment");
        first_replacement_increment.request_output();
        const miaow::TaskHandle second_replacement_increment =
            job.add_task(replacement, "increment");
        second_replacement_increment.request_output();
        const miaow::TaskHandle other_increment = job.add_task(other_, "increment");
        other_increment.request_output();
    }

    // Save failure grouping and identity observations for checks against the task records
    caf::config_value finalize() override {
        caf::config_value::dictionary output{
            {"rejected_closed_unit", caf::config_value{rejected_closed_unit_}},
            {"callbacks", caf::config_value{std::move(callbacks_)}},
            {"failed_unit_matches_target", caf::config_value{failed_unit_matches_target_}},
            {"failed_tasks_reported_with_unit_failure",
             caf::config_value{failed_tasks_reported_with_unit_failure_}},
            {"replacement_has_new_id", caf::config_value{replacement_has_new_id_}}};
        return caf::config_value{std::move(output)};
    }

  private:
    miaow::TaskExecutorId counter_executor_;
    miaow::TaskExecutorId failing_executor_;
    miaow::UnitHandle target_{};
    miaow::UnitHandle other_{};
    caf::config_value::list callbacks_;
    std::int64_t failed_tasks_reported_with_unit_failure_{0};
    bool rejected_closed_unit_{false};
    bool failed_unit_matches_target_{false};
    bool replacement_has_new_id_{false};
};

// Preserve a timeout while the child finishes or exceeds its cleanup grace period
class SubprocessShutdownController final : public miaow::JobController {
  public:
    SubprocessShutdownController(miaow::TaskExecutorId subprocess_executor,
                                 miaow::TaskExecutorId counter_executor,
                                 miaow::TaskGenerationPolicy policy,
                                 caf::config_value::dictionary worker_config)
        : JobController(policy), subprocess_executor_(subprocess_executor),
          counter_executor_(counter_executor), worker_config_(std::move(worker_config)) {}

    void initialize(miaow::Job& job) override {
        // Hold an inheritable file lock across the PMIx launch.
        lock_parent_file();

        target_ = job.add_unit("subprocess", subprocess_executor_);
        other_ = job.add_unit("other", counter_executor_);
        const miaow::TaskHandle configure =
            job.add_task(target_, "configure", worker_config_);
        configure.request_output();
    }

    void callback(miaow::Job& job, std::span<const miaow::TaskHandle> completed_tasks,
                  std::span<const miaow::UnitFailure> failed_units) override {
        callbacks_.push_back(describe_callback(completed_tasks, failed_units));
        for (const miaow::TaskHandle& completed_task : completed_tasks) {
            const miaow::TaskTiming timing = job.timing(completed_task);
            if (completed_task.id() == 0 &&
                job.record(completed_task)->status_ == miaow::TaskStatus::succeeded) {
                child_pid_ =
                    static_cast<pid_t>(caf::get<std::int64_t>(job.output(completed_task)));
                // A child that inherited the descriptor would keep the lock alive.
                lock_file_.reset();
                lock_parent_file();

                job.add_task(target_, "delay");
                job.add_task(target_, "queued");
                const miaow::TaskHandle other_increment = job.add_task(other_, "increment");
                other_increment.request_output();
            }
            if (completed_task.id() == 1 && timing.dispatch_offset_ns_ >= 0) {
                timeout_settled_offset_ =
                    std::chrono::nanoseconds{timing.completion_offset_ns_};
            }
            if (completed_task.id() == 3) {
                other_task_waited_for_shutdown_ =
                    timeout_settled_offset_ && timing.dispatch_offset_ns_ >= 0 &&
                    std::chrono::nanoseconds{timing.dispatch_offset_ns_} >=
                        *timeout_settled_offset_;
            }
        }
        if (!failed_units.empty()) {
            rejected_closed_unit_ = rejects_new_task(job, {target_, "increment"});

            // PRRTE owns the local child. Signal zero checks whether its PID still exists.
            child_reaped_before_callback_ =
                child_pid_ > 0 && ::kill(child_pid_, 0) == -1 && errno == ESRCH;
        }
    }

    caf::config_value finalize() override {
        caf::config_value::dictionary output{
            {"rejected_closed_unit", caf::config_value{rejected_closed_unit_}},
            {"child_reaped_before_callback",
             caf::config_value{child_reaped_before_callback_}},
            {"other_task_waited_for_shutdown",
             caf::config_value{other_task_waited_for_shutdown_}},
            {"callbacks", caf::config_value{std::move(callbacks_)}}};
        return caf::config_value{std::move(output)};
    }

  private:
    void lock_parent_file() {
        const auto& directory =
            caf::get<std::string>(worker_config_.container().at("output_directory"));
        lock_file_.reset(std::fopen((directory + ".lock").c_str(), "a"));
        if (!lock_file_ || ::flock(::fileno(lock_file_.get()), LOCK_EX | LOCK_NB) != 0) {
            throw std::runtime_error("could not acquire the parent file lock");
        }
    }

    miaow::TaskExecutorId subprocess_executor_;
    miaow::TaskExecutorId counter_executor_;
    caf::config_value::dictionary worker_config_;
    std::unique_ptr<std::FILE, decltype(&std::fclose)> lock_file_{nullptr, std::fclose};
    miaow::UnitHandle target_{};
    miaow::UnitHandle other_{};
    caf::config_value::list callbacks_;
    pid_t child_pid_{0};
    std::optional<std::chrono::nanoseconds> timeout_settled_offset_;
    bool rejected_closed_unit_{false};
    bool child_reaped_before_callback_{false};
    bool other_task_waited_for_shutdown_{false};
};

inline miaow::Job
make_job(miaow::TaskExecutorRegistry& registry, const nlohmann::json& config,
         const std::filesystem::path& output_root,
         std::map<TaskId, caf::config_value>* observed_outputs = nullptr) {
    const std::string scenario_name = config.at("scenario").get<std::string>();

    // Select delivery policy without changing the scenario's workload
    const std::string policy_name = config.value("task_generation_policy", "asynchronous");
    miaow::TaskGenerationPolicy policy = miaow::TaskGenerationPolicy::asynchronous;
    if (policy_name == "batch_synchronous") {
        policy = miaow::TaskGenerationPolicy::batch_synchronous;
    } else if (policy_name != "asynchronous") {
        throw std::invalid_argument("unknown task generation policy: " + policy_name);
    }

    // Registration stores factories; executor construction happens on first task demand
    const miaow::TaskExecutorId counter = registry.add<CounterTaskExecutor>(false);
    miaow::Job job;
    std::unique_ptr<JobController> controller;
    if (scenario_name == "task_dependencies") {
        controller = std::make_unique<DependencyController>(counter, policy);
    } else if (scenario_name == "release_after" ||
               scenario_name == "release_after_first_consumer") {
        const miaow::UnitHandle producer_unit = job.add_unit("producer", counter);
        const miaow::UnitHandle consumer_unit = job.add_unit("consumer", counter);
        const miaow::TaskHandle producer = job.add_task(producer_unit, "increment");
        const miaow::TaskHandle first =
            job.add_task(consumer_unit, "sum", producer.output(), 0);
        const miaow::TaskHandle second =
            job.add_task(consumer_unit, first, "sum", producer.output(), 0);
        for (const TaskHandle& task : {producer, first, second}) {
            task.request_output();
        }
        if (scenario_name == "release_after_first_consumer") {
            producer.release_after(first);
            controller = std::make_unique<miaow::JobController>(policy);
        } else {
            producer.release_after({first, second});
            controller = std::make_unique<ReleaseAfterController>(producer, second);
        }
    } else if (scenario_name == "executor_reports_receiver_down") {
        const miaow::UnitHandle unit = job.add_unit("counter", counter);
        job.add_task(unit, "report_receiver_down");
        job.add_task(unit, "increment");
        controller = std::make_unique<miaow::JobController>(policy);
    } else if (scenario_name == "removal_with_queued_work") {
        controller = std::make_unique<RemovalController>(counter, policy);
    } else if (scenario_name == "replacement_after_failure") {
        const miaow::TaskExecutorId failing = registry.add<CounterTaskExecutor>(true);
        controller = std::make_unique<ReplacementController>(counter, failing, policy);
    } else if (scenario_name == "subprocess_launch_failure" ||
               scenario_name == "subprocess_startup_timeout") {
        const std::string executable = scenario_name == "subprocess_launch_failure"
                                           ? (output_root / "missing-worker").string()
                                           : MIAOW_DELAYED_SUBPROCESS_PATH;
        const miaow::TaskExecutorId subprocess = registry.add_subprocess(executable);
        const miaow::UnitHandle target = job.add_unit("target", subprocess);
        const miaow::UnitHandle independent = job.add_unit("independent", counter);
        job.add_task(target, "increment");
        const miaow::TaskHandle independent_increment =
            job.add_task(independent, "increment");
        independent_increment.request_output();
        controller = std::make_unique<SubprocessLaunchFailureController>(policy);
    } else if (scenario_name == "subprocess_shutdown" ||
               scenario_name == "subprocess_shutdown_forced") {
        caf::config_value::dictionary worker_config{
            {"output_directory", caf::config_value{(output_root / "shutdown").string()}},
            {"execution_delay_ms",
             caf::config_value{config.value<std::int64_t>("execution_delay_ms", 1500)}},
            {"cleanup_delay_ms",
             caf::config_value{config.value<std::int64_t>("cleanup_delay_ms", 100)}}};
        const miaow::TaskExecutorId subprocess =
            registry.add_subprocess(MIAOW_SUBPROCESS_SHUTDOWN_WORKER_PATH);
        if (scenario_name == "subprocess_shutdown_forced") {
            // Finish the job after configuration so shutdown interrupts no active task.
            const miaow::UnitHandle target = job.add_unit("subprocess", subprocess);
            job.add_task(target, "configure", worker_config);
            controller = std::make_unique<miaow::JobController>(policy);
        } else {
            controller =
                std::make_unique<SubprocessShutdownController>(subprocess, counter, policy,
                                                               std::move(worker_config));
        }
    } else {
        throw std::invalid_argument("unknown unit lifecycle scenario: " + scenario_name);
    }

    if (observed_outputs) {
        controller =
            std::make_unique<TaskOutputObserver>(std::move(controller), *observed_outputs);
    }
    job.set_controller(std::move(controller));
    return job;
}

} // namespace miaow::tests::unit_lifecycle
