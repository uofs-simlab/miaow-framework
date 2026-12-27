#pragma once

/**
 * Exchange complete temperature snapshots between two retained BMI heat models. This is
 * done here by building a fixed DAG of tasks representing the coupling steps.
 */
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "bmi_heat.hxx"
#include "miaow.hpp"
#include "miaow_bmi.hpp"
#include <nlohmann/json.hpp>

namespace miaow::examples::model_coupling {

constexpr std::array unit_labels{"source", "receiver"};

// Save the field and clock queries that the caller will display after the job ends.
// A source field can also be fetched directly by the receiver for its next update.
class CouplingController final : public miaow::JobController {
  public:
    void callback(miaow::Job& job, std::span<const miaow::TaskId> completed,
                  std::span<const miaow::UnitFailure> failed_units) override {
        JobController::callback(job, completed, failed_units);
        for (miaow::TaskId id : completed) {
            const Task& task = job.task(id);
            const std::string& model = job.unit_label(task.unit_id_);
            // Each model's reads form a dependency chain, so its history is in time order.
            if (task.operation_ == "get_value") {
                samples_[model + "_temperatures"].as_list().push_back(job.output(id));
            } else if (task.operation_ == "get_current_time") {
                samples_.emplace(model + "_time", job.output(id));
            }
        }
    }

    caf::config_value finalize() override {
        return caf::config_value{std::move(samples_)};
    }

  private:
    caf::config_value::dictionary samples_{{"source_temperatures",
                                            caf::config_value{caf::config_value::list{}}},
                                           {"receiver_temperatures",
                                            caf::config_value{caf::config_value::list{}}}};
};

// Build the complete coupling DAG for one source and one receiver heat model
inline miaow::Job make_job(miaow::TaskExecutorId heat, const nlohmann::json& config,
                           std::optional<ProcessRank> source_rank = std::nullopt,
                           std::optional<ProcessRank> receiver_rank = std::nullopt) {
    const std::int64_t number_of_steps = config.value("number_of_steps", std::int64_t{3});
    if (number_of_steps < 0) {
        throw std::invalid_argument("number_of_steps must be non-negative");
    }

    // Declare the two model units
    miaow::Job job;
    job.set_controller(std::make_unique<CouplingController>());
    const miaow::SimulationUnitId source = job.add_unit(unit_labels[0], heat, source_rank);
    const miaow::SimulationUnitId receiver =
        job.add_unit(unit_labels[1], heat, receiver_rank);

    // Initialize both models using the shared heat configuration
    const std::string temperature = "plate_surface__temperature";
    caf::config_value::dictionary model_config;
    model_config.insert("init_config",
                        std::filesystem::absolute("data/configs/heat.txt").string());
    const miaow::TaskId source_initialized =
        job.add_task(source, "initialize", model_config);
    const miaow::TaskId receiver_initialized =
        job.add_task(receiver, "initialize", model_config);

    // Seed the source with a central 1 K pulse on its 5 by 5 grid
    caf::config_value::list initial_field(25, caf::config_value{0.0});
    initial_field[12] = caf::config_value{1.0};

    // Set the initial temperature field on the source model and previous task IDs
    miaow::TaskId previous_source_task =
        job.add_task(source, source_initialized, "set_value", temperature,
                     std::move(initial_field));
    miaow::TaskId previous_receiver_task = receiver_initialized;

    // Build the coupling time steps
    for (std::int64_t step = 0; step < number_of_steps; ++step) {
        // Advance the source and capture its temperature field
        const miaow::TaskId source_update =
            job.add_task(source, previous_source_task, "update");
        const miaow::TaskId source_snapshot =
            job.add_task(source, source_update, "get_value", temperature);

        job.request_output(source_snapshot);

        // Transfer after both the source read and receiver's preceding work finish
        const miaow::TaskId receiver_set_value =
            job.add_task(receiver, previous_receiver_task, "set_value", temperature,
                         miaow::output_of(source_snapshot));

        // Advance the receiver using the transferred field
        const miaow::TaskId receiver_update =
            job.add_task(receiver, receiver_set_value, "update");

        // Capture the receiver field before its next write
        previous_receiver_task =
            job.add_task(receiver, receiver_update, "get_value", temperature);
        job.request_output(previous_receiver_task);

        // The source can advance again as soon as its snapshot has been captured
        previous_source_task = source_snapshot;
    }

    // Query final model times before explicitly finalizing each model
    for (const auto& [unit, previous_task] :
         {std::pair{source, previous_source_task},
          std::pair{receiver, previous_receiver_task}}) {
        const miaow::TaskId get_current_time =
            job.add_task(unit, previous_task, "get_current_time");
        job.request_output(get_current_time);
        job.add_task(unit, get_current_time, "finalize");
    }

    return job;
}

// The single-process example registers its executor when building the job.
inline miaow::Job make_job(miaow::TaskExecutorRegistry& registry,
                           const nlohmann::json& config) {
    return make_job(registry.add<miaow::StaticBmiTaskExecutor<BmiHeat>>(), config);
}

} // namespace miaow::examples::model_coupling
