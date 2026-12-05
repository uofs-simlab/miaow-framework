#include <array>
#include <cstddef>
#include <exception>
#include <iomanip>
#include <iostream>
#include <utility>
#include <vector>

#include "miaow.hpp"
#include "miaow_io.hpp"
#include "../config.hpp"
#include "model_coupling.hpp"

int main(int argc, char* argv[]) {
    try {
        // Resolve relative model inputs and common runtime options
        if (!miaow::ensure_expected_run_dir(MIAOW_MODEL_COUPLING_RUN_DIR)) {
            return 1;
        }
        miaow::RuntimeOptions options;
        const nlohmann::json config = read_example_config(argc, argv, options);
        miaow::TaskExecutorRegistry registry;
        miaow::Job job = miaow::examples::model_coupling::make_job(registry, config);
        miaow::Runtime runtime(registry, options);

        miaow::JobHandle job_handle = runtime.submit_job(std::move(job));
        const miaow::JobRecord record = job_handle.get();

        miaow::print_job_summary(record);
        if (!miaow::all_tasks_succeeded(record)) {
            return 1;
        }

        // Display recorded centre temperatures and final model clocks
        std::cout << "\nCentre temperatures (K) and final times (seconds):\n"
                  << std::setprecision(10);
        const auto& outputs = caf::get<caf::config_value::dictionary>(record.output_);
        const auto& source =
            caf::get<caf::config_value::list>(outputs, "source_temperatures");
        const auto& receiver =
            caf::get<caf::config_value::list>(outputs, "receiver_temperatures");
        for (std::size_t step = 0; step < source.size(); ++step) {
            const auto& source_field = caf::get<caf::config_value::list>(source[step]);
            const auto& receiver_field = caf::get<caf::config_value::list>(receiver[step]);
            std::cout << "  source: " << caf::get<double>(source_field[12]) << " K\n"
                      << "  receiver: " << caf::get<double>(receiver_field[12]) << " K\n";
        }
        for (const std::string model : miaow::examples::model_coupling::unit_labels) {
            std::cout << "  " << model << ": " << caf::get<double>(outputs, model + "_time")
                      << " s\n";
        }
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << exception.what() << '\n';
        return 1;
    }
}
