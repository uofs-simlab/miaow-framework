#include "miaow_bmi.hpp"

// Retain one dynamic BMI executor across the subprocess's tasks
int main(int argc, char* argv[]) {
    miaow::TaskExecutorRegistry registry;
    const miaow::TaskExecutorId executor = registry.add<miaow::DynamicBmiTaskExecutor>();
    return miaow::run_subprocess_worker(argc, argv, registry, executor);
}
