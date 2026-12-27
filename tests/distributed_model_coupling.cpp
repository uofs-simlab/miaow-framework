#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>

#include "../examples/10_model_coupling/model_coupling.hpp"
#include "miaow_io.hpp"

class CouplingExecutor final : public miaow::TaskExecutor {
  public:
    caf::result<miaow::TaskResult> execute(const miaow::Task& task) override {
        // The repeated program on rank 1 should arrive by ID after its first use.
        if (task.program_) {
            if (received_program_) {
                return miaow::make_failed_task_result(
                    "received the same BMI instructions twice");
            }
            received_program_ = true;
        }
        if (task.operation_ != "produce" && task.operation_ != "consume") {
            return model_.execute(task);
        }
        // A successful task may return null, including across processes.
        if (task.operation_ == "consume" && task.args_.at(0) != caf::config_value{}) {
            return miaow::make_failed_task_result("expected a null output");
        }
        return miaow::TaskResult{miaow::TaskStatus::succeeded, ""};
    }

  private:
    miaow::StaticBmiTaskExecutor<BmiHeat> model_;
    bool received_program_{false};
};

int main(int argc, char* argv[]) {
    using miaow::examples::model_coupling::make_job;

    miaow::TaskExecutorRegistry registry;
    const miaow::TaskExecutorId coupling = registry.add<CouplingExecutor>();
    // CTest passes only the reference directory. Child launches receive CAF options.
    if (argc > 2) {
        return miaow::run_subprocess_worker(argc, argv, registry, coupling);
    }

    const miaow::TaskExecutorId heat =
        registry.add<miaow::StaticBmiTaskExecutor<BmiHeat>>();
    const miaow::TaskExecutorId isolated_coupling = registry.add_subprocess(argv[0]);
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

    const auto check_null = [&](miaow::TaskExecutorId producer,
                                miaow::TaskExecutorId consumer, miaow::ProcessRank from,
                                miaow::ProcessRank to) {
        miaow::Job job;
        const miaow::SimulationUnitId source = job.add_unit("source", producer, from);
        const miaow::SimulationUnitId receiver = job.add_unit("receiver", consumer, to);
        const miaow::TaskId id = job.add_task(source, "produce");
        job.add_task(receiver, "consume", miaow::output_of(id));
        miaow::JobHandle handle = runtime.submit_job(std::move(job));
        return miaow::all_tasks_succeeded(handle.get());
    };

    if (runtime.process_count() == 2) {
        // With both ranks omitted, round-robin placement assigns the source to rank 0
        // and the receiver to rank 1.
        const bool passed = check_job(make_job(heat, config), 0, 1) &&
                            check_null(coupling, coupling, 1, 0) &&
                            check_null(isolated_coupling, isolated_coupling, 0, 1) &&
                            check_null(isolated_coupling, isolated_coupling, 1, 1);
        if (!passed) {
            return 1;
        }

        // Run on another rank without starting a subprocess.
        miaow::Job job;
        const miaow::SimulationUnitId unit = job.add_unit("remote", coupling, 1);
        const miaow::TaskId initialized =
            job.add_task(unit, "initialize",
                         std::filesystem::absolute("data/configs/heat.txt").string());
        const miaow::BmiProgram program = miaow::cache_on_first_use({miaow::BmiUpdate{}});
        const miaow::TaskId first = job.add_task(unit, initialized, program);
        const miaow::TaskId second = job.add_task(unit, first, program);
        job.add_task(unit, second, "finalize");
        miaow::JobHandle handle = runtime.submit_job(std::move(job));
        return miaow::all_tasks_succeeded(handle.get()) ? 0 : 1;
    }

    // Start with isolated units before any job connects ranks 1 and 2.
    // Explicit placement leaves the next automatic rank at 0. The last two jobs
    // share the round-robin sequence, wrapping from 2 to 0.
    const bool passed = check_job(make_job(isolated_coupling, config, 1, 2), 1, 2) &&
                        check_null(isolated_coupling, coupling, 1, 2) &&
                        check_null(coupling, isolated_coupling, 1, 2) &&
                        check_job(make_job(heat, config, 1, 2), 1, 2) &&
                        check_job(make_job(heat, config), 0, 1) &&
                        check_job(make_job(heat, config), 2, 0);
    return passed ? 0 : 1;
}
