#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>

#include "../examples/10_model_coupling/model_coupling.hpp"
#include "miaow_io.hpp"

// A successful task may return null, including when another rank consumes its output.
class NullOutputExecutor final : public miaow::TaskExecutor {
  public:
    caf::result<miaow::TaskResult> execute(const miaow::Task& task) override {
        if (task.operation_ == "consume" && task.args_.at(0) != caf::config_value{}) {
            return miaow::make_failed_task_result("expected a null output");
        }
        return miaow::TaskResult{miaow::TaskStatus::succeeded, ""};
    }
};

int main(int argc, char* argv[]) {
    using miaow::examples::model_coupling::make_job;

    // CTest passes only the reference directory. Child launches receive CAF options.
    if (argc > 2) {
        miaow::StaticBmiTaskExecutor<BmiHeat> model;
        return miaow::run_subprocess_worker(argc, argv, [&](const miaow::Task& task) {
            return model.execute(task);
        });
    }

    // Register the heat model on every rank before starting the runtime.
    miaow::TaskExecutorRegistry registry;
    const miaow::TaskExecutorId heat =
        registry.add<miaow::StaticBmiTaskExecutor<BmiHeat>>();
    const miaow::TaskExecutorId isolated_heat = registry.add_subprocess(argv[0]);
    const miaow::TaskExecutorId null_output = registry.add<NullOutputExecutor>();
    miaow::RuntimeOptions options{2};
    options.output_root_ = argv[1];
    miaow::Runtime runtime(registry, options);
    if (!runtime.is_coordinator()) {
        return runtime.wait_for_shutdown();
    }

    // The CTest fixture writes the single-process temperatures and clocks in run_0.
    const std::filesystem::path root{options.output_root_};
    const nlohmann::json reference =
        nlohmann::json::parse(std::ifstream{root / "run_0/job_0.json"}).at("output");
    const nlohmann::json config = nlohmann::json::object();
    const auto check_job = [&](miaow::Job job, miaow::ProcessRank source,
                               miaow::ProcessRank receiver) {
        miaow::JobHandle handle = runtime.submit_job(std::move(job));
        const miaow::JobRecord record = handle.get();
        if (!miaow::all_tasks_succeeded(record)) {
            miaow::print_job_summary(record);
            return false;
        }

        const std::filesystem::path path =
            std::filesystem::path(runtime.run_directory()) /
            ("job_" + std::to_string(record.job_id_) + ".json");
        const nlohmann::json report = nlohmann::json::parse(std::ifstream{path});
        const auto& units = report.at("profile").at("units");
        if (units.at(0).at("process_rank") != source ||
            units.at(1).at("process_rank") != receiver) {
            std::cerr << path << " expected source rank " << source << " and receiver rank "
                      << receiver << '\n';
            return false;
        }
        if (report.at("output") != reference) {
            std::cerr << path << " differs from the single-process coupling output\n";
            return false;
        }
        return true;
    };

    if (runtime.process_count() == 2) {
        if (!check_job(make_job(heat, config), 0, 1)) {
            return 1;
        }
        miaow::Job job;
        const miaow::SimulationUnitId source = job.add_unit("source", null_output, 1);
        const miaow::SimulationUnitId receiver = job.add_unit("receiver", null_output, 0);
        const miaow::TaskId id = job.add_task(source, "produce");
        job.add_task(receiver, "consume", miaow::output_of(id));
        miaow::JobHandle handle = runtime.submit_job(std::move(job));
        return miaow::all_tasks_succeeded(handle.get()) ? 0 : 1;
    }

    // Transfer between two non-coordinator ranks, then check that explicit placement
    // leaves the round-robin order unchanged and automatic placement spans jobs.
    const bool passed = check_job(make_job(heat, config, 1, 2), 1, 2) &&
                        check_job(make_job(heat, config), 0, 1) &&
                        check_job(make_job(heat, config), 2, 0) &&
                        check_job(make_job(isolated_heat, config, 1, 2), 1, 2);
    return passed ? 0 : 1;
}
