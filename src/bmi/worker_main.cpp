#include "miaow_bmi.hpp"

#include <string>
#include <string_view>

// Retain one dynamic BMI executor across the subprocess's tasks
int main(int argc, char* argv[]) {
    // The registry appends the plugin arguments after the parent registration options.
    if (argc < 3) {
        return 1;
    }
    const std::string_view backend = argv[argc - 2];
    if (backend != "cpp" && backend != "fortran") {
        return 1;
    }
    miaow::TaskExecutorRegistry registry;
    const miaow::TaskExecutorId executor =
        registry.add<miaow::DynamicBmiTaskExecutor>(backend == "cpp"
                                                        ? miaow::DynamicBmiBackend::cpp
                                                        : miaow::DynamicBmiBackend::fortran,
                                                    std::string{argv[argc - 1]});
    return miaow::run_subprocess_worker(argc - 2, argv, registry, executor);
}
