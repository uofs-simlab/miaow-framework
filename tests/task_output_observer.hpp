#pragma once

#include <map>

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

    void callback(Job& job, std::span<const TaskId> completed,
                  std::span<const UnitFailure> failures) override {
        for (TaskId id : completed) {
            if (job.task(id).deliver_output_to_job_) {
                outputs_.try_emplace(id);
            }
        }
        controller_->callback(job, completed, failures);
    }

    caf::config_value finalize() override {
        for (auto& [id, value] : outputs_) {
            value = job_->output(id);
        }
        return controller_->finalize();
    }

  private:
    std::unique_ptr<JobController> controller_;
    std::map<TaskId, caf::config_value>& outputs_;
    Job* job_{nullptr};
};

} // namespace miaow::tests
