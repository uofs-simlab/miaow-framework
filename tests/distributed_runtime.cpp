#include <cstdlib>
#include <iostream>
#include <string>

#include "miaow.hpp"
#include "miaow_bmi.hpp"

int main() {
    // PRRTE supplies the rank before PMIx initialization consumes the environment.
    const char* launch_rank = std::getenv("PMIX_RANK");
    const std::string rank = launch_rank ? launch_rank : "";
    miaow::TaskExecutorRegistry registry;
    registry.add<miaow::DynamicBmiTaskExecutor>(miaow::DynamicBmiBackend::cpp, "unused");
    miaow::Runtime runtime(registry);

    // Construction on rank zero waits for a reply from the other process manager.
    if (runtime.process_count() != 2 || std::to_string(runtime.rank()) != rank ||
        runtime.is_coordinator() != (rank == "0")) {
        std::cerr << "Unexpected runtime identity on PRRTE rank " << rank << '\n';
        return 1;
    }
    if (!runtime.is_coordinator()) {
        return runtime.wait_for_shutdown();
    }
    return 0;
}
