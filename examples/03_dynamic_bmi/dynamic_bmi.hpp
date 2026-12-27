#pragma once

/**
 * Build a dynamic-BMI job for C++ and Fortran heat models.
 */

#include <exception>
#include <filesystem>
#include <string>

#include "miaow.hpp"
#include "miaow_bmi.hpp"
#include <nlohmann/json.hpp>

namespace miaow::examples::dynamic_bmi {

inline miaow::Job make_job(miaow::TaskExecutorRegistry& registry,
                           const nlohmann::json& config) {
    // Leave bare library names to the dynamic loader
    const auto plugin_path = [](const std::filesystem::path& path) {
        return path.has_parent_path() ? std::filesystem::absolute(path).string()
                                      : path.string();
    };
    const std::string cpp_heat_plugin_path =
        plugin_path(config.value("cpp_plugin", MIAOW_CPP_HEAT_PLUGIN_PATH));
    const std::string fortran_heat_plugin_path =
        plugin_path(config.value("fortran_plugin", MIAOW_FORTRAN_HEAT_PLUGIN_PATH));

    // An empty initialization path selects the model defaults
    std::string heat_config =
        config.value("init_config", "data/configs/config_dynamic_heat.txt");
    if (!heat_config.empty()) {
        heat_config = std::filesystem::absolute(heat_config).string();
    }
    const double tolerance_seconds =
        config.value("time_step_tolerance_seconds",
                     miaow::default_bmi_time_step_tolerance_seconds);

    // Each plugin runs in the parent and in a dedicated subprocess.
    using miaow::DynamicBmiBackend;
    using miaow::DynamicBmiTaskExecutor;
    const miaow::TaskExecutorId cpp =
        registry.add<DynamicBmiTaskExecutor>(DynamicBmiBackend::cpp, cpp_heat_plugin_path);
    const miaow::TaskExecutorId fortran =
        registry.add<DynamicBmiTaskExecutor>(DynamicBmiBackend::fortran,
                                             fortran_heat_plugin_path);
    const miaow::TaskExecutorId cpp_child =
        registry.add_bmi_subprocess(DynamicBmiBackend::cpp, cpp_heat_plugin_path);
    const miaow::TaskExecutorId fortran_child =
        registry.add_bmi_subprocess(DynamicBmiBackend::fortran, fortran_heat_plugin_path);

    miaow::Job job;
    const auto run = [&](const std::string& label, miaow::TaskExecutorId executor) {
        const miaow::SimulationUnitId unit = job.add_unit(label, executor);
        job.add_task(unit, "run", heat_config, tolerance_seconds);
    };
    run("in_process_0", cpp);
    run("in_process_1", fortran);
    run("subprocess_0", cpp_child);
    run("subprocess_1", fortran_child);

    return job;
}

} // namespace miaow::examples::dynamic_bmi
