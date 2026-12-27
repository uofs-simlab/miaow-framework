# Tests for the MIAOW framework (see documentation for details)
#
if(MIAOW_USE_PMIX)
    find_program(PRTERUN_EXECUTABLE prterun)
    if(PRTERUN_EXECUTABLE)
        add_executable(miaow_distributed_runtime distributed_runtime.cpp)
        target_link_libraries(miaow_distributed_runtime PRIVATE miaow)
        add_test(NAME miaow_distributed_runtime
            COMMAND "${PRTERUN_EXECUTABLE}" -n 2 $<TARGET_FILE:miaow_distributed_runtime>)
        set_tests_properties(miaow_distributed_runtime PROPERTIES
            LABELS distributed PROCESSORS 2 TIMEOUT 90)
    endif()
endif()

# Compile the shared numerical and file-format assertions once
add_library(miaow_job_record_checks OBJECT job_record_checks.cpp)
target_compile_features(miaow_job_record_checks PRIVATE cxx_std_20)
target_link_libraries(miaow_job_record_checks PUBLIC
    miaow nlohmann_json::nlohmann_json Boost::unit_test_framework)
target_include_directories(miaow_job_record_checks PRIVATE
    "${PROJECT_BINARY_DIR}/generated")
add_dependencies(miaow_job_record_checks miaow_build_info)

# Host controlled task and cleanup delays in a real child process
add_executable(miaow_subprocess_shutdown_worker subprocess_shutdown_worker.cpp)
target_compile_features(miaow_subprocess_shutdown_worker PRIVATE cxx_std_20)
target_link_libraries(miaow_subprocess_shutdown_worker PRIVATE miaow)

# Share unit-lifetime workloads with the in-process regression checker
add_executable(miaow_simulation_unit_lifecycle_driver simulation_unit_lifecycle_driver.cpp)
target_compile_features(miaow_simulation_unit_lifecycle_driver PRIVATE cxx_std_20)
target_link_libraries(miaow_simulation_unit_lifecycle_driver PRIVATE
    miaow nlohmann_json::nlohmann_json)
target_compile_definitions(miaow_simulation_unit_lifecycle_driver PRIVATE
    MIAOW_DELAYED_SUBPROCESS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/delayed_subprocess.sh"
    MIAOW_SUBPROCESS_SHUTDOWN_WORKER_PATH="$<TARGET_FILE:miaow_subprocess_shutdown_worker>")
add_dependencies(miaow_simulation_unit_lifecycle_driver miaow_subprocess_shutdown_worker)

include("${PROJECT_SOURCE_DIR}/cmake/miaow_example.cmake")
foreach(scenario removal_with_queued_work replacement_after_failure task_dependencies)
    foreach(variant IN ITEMS "" "_concurrent" "_batch_synchronous"
            "_batch_synchronous_concurrent")
        miaow_add_example_test(
            TEST_NAME miaow_simulation_unit_${scenario}${variant}
            EXECUTABLE_TARGET miaow_simulation_unit_lifecycle_driver
            REGRESSION simulation_unit_${scenario}
            CASE_FILE "${CMAKE_CURRENT_SOURCE_DIR}/cases/unit_${scenario}${variant}.json"
        )
    endforeach()
endforeach()

foreach(scenario release_after release_after_first_consumer)
    miaow_add_example_test(
        TEST_NAME miaow_simulation_unit_${scenario}
        EXECUTABLE_TARGET miaow_simulation_unit_lifecycle_driver
        REGRESSION simulation_unit_${scenario}
        CASE_FILE "${CMAKE_CURRENT_SOURCE_DIR}/cases/unit_${scenario}.json"
    )
endforeach()
miaow_add_example_test(
    TEST_NAME miaow_simulation_unit_executor_reports_receiver_down
    EXECUTABLE_TARGET miaow_simulation_unit_lifecycle_driver
    REGRESSION simulation_unit_executor_reports_receiver_down
    CASE_FILE "${CMAKE_CURRENT_SOURCE_DIR}/cases/unit_executor_reports_receiver_down.json"
)
miaow_add_example_test(
    TEST_NAME miaow_subprocess_launch_failure
    EXECUTABLE_TARGET miaow_simulation_unit_lifecycle_driver
    REGRESSION subprocess_launch_failure
    CASE_FILE "${CMAKE_CURRENT_SOURCE_DIR}/cases/subprocess_launch_failure.json"
)

miaow_add_example_test(
    TEST_NAME miaow_subprocess_startup_timeout
    EXECUTABLE_TARGET miaow_simulation_unit_lifecycle_driver
    REGRESSION subprocess_startup_timeout
    SUBPROCESS
    CASE_FILE "${CMAKE_CURRENT_SOURCE_DIR}/cases/subprocess_startup_timeout.json"
)

foreach(scenario within_grace grace_expired)
    miaow_add_example_test(
        TEST_NAME miaow_subprocess_shutdown_${scenario}
        EXECUTABLE_TARGET miaow_simulation_unit_lifecycle_driver
        REGRESSION subprocess_shutdown
        SUBPROCESS
        CASE_FILE "${CMAKE_CURRENT_SOURCE_DIR}/cases/subprocess_shutdown_${scenario}.json"
    )
endforeach()

miaow_add_example_test(
    TEST_NAME miaow_subprocess_shutdown_forced
    EXECUTABLE_TARGET miaow_simulation_unit_lifecycle_driver
    REGRESSION subprocess_shutdown_forced
    SUBPROCESS
    CASE_FILE "${CMAKE_CURRENT_SOURCE_DIR}/cases/subprocess_shutdown_forced.json"
)
