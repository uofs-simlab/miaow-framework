# Build the C++ and Fortran heat model plugins
include("${PROJECT_SOURCE_DIR}/cmake/miaow_heat_models.cmake")
miaow_add_cpp_heat_model()
miaow_add_fortran_heat_model()

# Build the driver that submits tasks using both plugins
add_executable(miaow_dynamic_bmi
    main.cpp
)

target_compile_features(miaow_dynamic_bmi PRIVATE cxx_std_20)
target_link_libraries(miaow_dynamic_bmi PRIVATE miaow nlohmann_json::nlohmann_json)
add_dependencies(miaow_dynamic_bmi miaow_subprocess)
target_compile_definitions(miaow_dynamic_bmi PRIVATE
    MIAOW_DYNAMIC_BMI_RUN_DIR="${CMAKE_CURRENT_LIST_DIR}"
)

# Compile the final plugin filenames into the driver and add build dependencies
miaow_attach_plugin_paths(miaow_dynamic_bmi
    MIAOW_CPP_HEAT_PLUGIN_PATH      miaow_dynamic_cpp_heat_plugin
    MIAOW_FORTRAN_HEAT_PLUGIN_PATH  miaow_dynamic_fortran_heat_plugin
)

# Place the binary in the example directory for source-relative execution
set_target_properties(miaow_dynamic_bmi PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
)

if(BUILD_TESTING)
    miaow_add_example_test(
        TEST_NAME miaow_example_03_dynamic_bmi
        SUBPROCESS
        EXECUTABLE_TARGET miaow_dynamic_bmi
        REGRESSION dynamic_bmi
        EXTERNAL_MODEL
    )
    # Zero tolerance still reaches time 10 exactly after forty 0.25-second updates
    miaow_add_example_test(
        TEST_NAME miaow_example_03_dynamic_bmi_zero_tolerance
        SUBPROCESS
        EXECUTABLE_TARGET miaow_dynamic_bmi
        REGRESSION dynamic_bmi
        CASE_FILE "${PROJECT_SOURCE_DIR}/tests/cases/dynamic_zero_tolerance.json"
        EXTERNAL_MODEL
    )
    miaow_add_example_test(
        TEST_NAME miaow_example_03_dynamic_bmi_zero_duration
        SUBPROCESS
        EXECUTABLE_TARGET miaow_dynamic_bmi
        REGRESSION dynamic_bmi_zero_duration
        CASE_FILE "${PROJECT_SOURCE_DIR}/tests/cases/dynamic_zero_duration.json"
        EXTERNAL_MODEL
    )

    # Failure cases cover loading, tolerance validation, and the final update boundary
    foreach(scenario missing_cpp_plugin missing_fortran_plugin invalid_tolerance
                     negative_tolerance tolerance_boundary overshoot)
        miaow_add_example_test(
            TEST_NAME miaow_example_03_dynamic_bmi_${scenario}
            SUBPROCESS
            EXECUTABLE_TARGET miaow_dynamic_bmi
            REGRESSION expected_failure
            CASE_FILE "${PROJECT_SOURCE_DIR}/tests/cases/dynamic_${scenario}.json"
            EXTERNAL_MODEL
        )
    endforeach()

    # Run dispatch scenarios through the saved-record regression checker
    add_executable(miaow_bmi_dispatch_driver
        "${PROJECT_SOURCE_DIR}/tests/bmi_task_dispatch_driver.cpp")
    target_compile_features(miaow_bmi_dispatch_driver PRIVATE cxx_std_20)
    target_link_libraries(miaow_bmi_dispatch_driver PRIVATE
        miaow miaow_dynamic_cpp_heat_plugin nlohmann_json::nlohmann_json)
    miaow_attach_plugin_paths(miaow_bmi_dispatch_driver
        MIAOW_CPP_HEAT_PLUGIN_PATH      miaow_dynamic_cpp_heat_plugin
        MIAOW_FORTRAN_HEAT_PLUGIN_PATH  miaow_dynamic_fortran_heat_plugin
    )
    add_dependencies(miaow_bmi_dispatch_driver miaow_subprocess)
    miaow_add_example_test(
        TEST_NAME miaow_bmi_values
        SUBPROCESS
        EXECUTABLE_TARGET miaow_bmi_dispatch_driver
        REGRESSION bmi_values
        CASE_FILE "${PROJECT_SOURCE_DIR}/tests/cases/bmi_values.json"
        EXTERNAL_MODEL
    )
    miaow_add_example_test(
        TEST_NAME miaow_bmi_cached_sequence
        SUBPROCESS
        EXECUTABLE_TARGET miaow_bmi_dispatch_driver
        REGRESSION bmi_cached_sequence
        CASE_FILE "${PROJECT_SOURCE_DIR}/tests/cases/bmi_cached_sequence.json"
        EXTERNAL_MODEL
    )
    miaow_add_example_test(
        TEST_NAME miaow_bmi_static_lifecycle
        EXECUTABLE_TARGET miaow_bmi_dispatch_driver
        REGRESSION bmi_lifecycle
        CASE_FILE "${PROJECT_SOURCE_DIR}/tests/cases/bmi_static_lifecycle.json"
        EXTERNAL_MODEL
    )
    foreach(backend cpp fortran)
        miaow_add_example_test(
            TEST_NAME miaow_bmi_dynamic_${backend}_lifecycle
            EXECUTABLE_TARGET miaow_bmi_dispatch_driver
            REGRESSION bmi_lifecycle
            CASE_FILE "${PROJECT_SOURCE_DIR}/tests/cases/bmi_dynamic_${backend}_lifecycle.json"
            EXTERNAL_MODEL
        )
        miaow_add_example_test(
            TEST_NAME miaow_bmi_subprocess_${backend}_lifecycle
            SUBPROCESS
            EXECUTABLE_TARGET miaow_bmi_dispatch_driver
            REGRESSION bmi_lifecycle
            CASE_FILE "${PROJECT_SOURCE_DIR}/tests/cases/bmi_subprocess_${backend}_lifecycle.json"
            EXTERNAL_MODEL
        )
    endforeach()
    foreach(operation initialize update get_current_time finalize)
        miaow_add_example_test(
            TEST_NAME miaow_bmi_${operation}_failure
            EXECUTABLE_TARGET miaow_bmi_dispatch_driver
            REGRESSION bmi_failure_recovery
            CASE_FILE "${PROJECT_SOURCE_DIR}/tests/cases/bmi_${operation}_failure.json"
            EXTERNAL_MODEL
        )
    endforeach()
    miaow_add_example_test(
        TEST_NAME miaow_bmi_task_dispatch
        SUBPROCESS
        EXECUTABLE_TARGET miaow_bmi_dispatch_driver
        REGRESSION expected_failure
        CASE_FILE "${PROJECT_SOURCE_DIR}/tests/cases/dynamic_unknown_operation.json"
        EXTERNAL_MODEL
    )
    miaow_add_example_test(
        TEST_NAME miaow_bmi_repeated_run_concurrent
        SUBPROCESS
        EXECUTABLE_TARGET miaow_bmi_dispatch_driver
        REGRESSION bmi_repeated_run
        CASE_FILE "${PROJECT_SOURCE_DIR}/tests/cases/dynamic_repeated_run_concurrent.json"
        EXTERNAL_MODEL
    )
endif()
