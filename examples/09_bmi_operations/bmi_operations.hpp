#pragma once

/**
 * Advance one statically linked BMI heat model through individual operations.
 */

#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <utility>

#include "bmi_heat.hxx"

#include "miaow.hpp"
#include "miaow_bmi.hpp"

namespace miaow::examples::bmi_operations {

// Advance one heat model through two updates, querying time between operations
class HeatStepController final : public miaow::JobController {
  public:
    void callback(miaow::Job& job, std::span<const miaow::TaskHandle> completed_tasks,
                  std::span<const miaow::UnitFailure> failed_units) override {
        if (!failed_units.empty()) {
            job.fail(failed_units.front().reason_);
            return;
        }
        const miaow::TaskHandle& completed_task = completed_tasks.back();
        const miaow::TaskRecord& result = *job.record(completed_task);
        if (result.status_ != miaow::TaskStatus::succeeded) {
            return;
        }

        // Retain the sampled model times as the controller's scientific output
        if (job.task(completed_task).operation_ == "get_current_time") {
            times_.push_back(job.output(completed_task));
        }

        // Each completion enables exactly one dependent operation
        constexpr std::array operations{"get_current_time", "update",
                                        "get_current_time", "update",
                                        "get_current_time", "finalize"};
        if (next_operation_ < operations.size()) {
            const std::string operation = operations[next_operation_++];
            const miaow::TaskHandle next = job.add_task(completed_task.unit(), operation);
            if (operation == "get_current_time") {
                next.request_output();
            }
        }
    }

    caf::config_value finalize() override {
        return caf::config_value{std::move(times_)};
    }

  private:
    std::size_t next_operation_{0};
    caf::config_value::list times_;
};

inline miaow::Job make_job(miaow::TaskExecutorRegistry& registry) {
    // Each unit retains its own executor and initialized model
    const miaow::TaskExecutorId heat =
        registry.add<miaow::StaticBmiTaskExecutor<BmiHeat>>();
    miaow::Job job;
    const miaow::UnitHandle unit = job.add_unit("heat", heat);
    job.add_task(
        unit, "initialize",
        std::filesystem::absolute("../01_heat/data/configs/config_400x400.txt").string());

    // The controller submits the next operation after each successful completion
    job.set_controller(std::make_unique<HeatStepController>());
    return job;
}

} // namespace miaow::examples::bmi_operations
