#pragma once

#include <map>
#include <vector>

#include "miaow.hpp"

namespace miaow::tests {

// The checker inspects these values after get(). Capture them at finalization so a
// value released after the last callback is observed in its released state.
class TaskOutputObserver final : public JobController {
  public:
    TaskOutputObserver(std::unique_ptr<JobController> controller,
                       std::map<TaskId, caf::config_value>& outputs)
        : JobController(controller->task_generation_policy()),
          controller_(std::move(controller)), outputs_(outputs) {}

    void initialize(Job& job) override {
        job_ = &job;
        controller_->initialize(job);
    }

    void callback(Job& job, std::span<const TaskHandle> completed,
                  std::span<const UnitFailure> failures) override {
        for (const TaskHandle& task : completed) {
            if (job.task(task).deliver_output_to_job_) {
                requested_.push_back(task);
            }
        }
        controller_->callback(job, completed, failures);
    }

    caf::config_value finalize() override {
        for (const TaskHandle& task : requested_) {
            outputs_[task.id()] = job_->output(task);
        }
        return controller_->finalize();
    }

  private:
    std::unique_ptr<JobController> controller_;
    std::map<TaskId, caf::config_value>& outputs_;
    std::vector<TaskHandle> requested_;
    Job* job_{nullptr};
};

} // namespace miaow::tests
