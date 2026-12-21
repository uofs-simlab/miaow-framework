# Reuse the existing pinned heat model and source-root override
include("${PROJECT_SOURCE_DIR}/cmake/miaow_bmi_model.cmake")
set(MIAOW_HEAT_MODEL_ROOT "" CACHE PATH
    "Path to a local bmi-example-cxx source tree")

miaow_add_bmi_model(
    MODEL_ROOT "${MIAOW_HEAT_MODEL_ROOT}"
    EXECUTABLE_TARGET miaow_model_coupling
    MODEL_LOCAL_SUBDIR "${miaow_cpp_heat_model_subdir}"
    MODEL_GIT_REPOSITORY "${miaow_cpp_heat_model_repository}"
    MODEL_GIT_TAG "${miaow_cpp_heat_model_revision}"
    EXECUTABLE_SOURCES main.cpp
    MODEL_SOURCES heat/heat.cxx heat/bmi_heat.cxx
    MODEL_INCLUDE_DIRS heat
    USE_MIAOW_BMI_INCLUDE
)
target_link_libraries(miaow_model_coupling PRIVATE nlohmann_json::nlohmann_json)
target_compile_definitions(miaow_model_coupling PRIVATE
    MIAOW_MODEL_COUPLING_RUN_DIR="${CMAKE_CURRENT_LIST_DIR}"
)

if(BUILD_TESTING)
    miaow_add_example_test(
        TEST_NAME miaow_example_10_model_coupling
        EXECUTABLE_TARGET miaow_model_coupling
        REGRESSION model_coupling
        EXTERNAL_MODEL
    )

    if(MIAOW_USE_PMIX AND PRTERUN_EXECUTABLE)
        # Use the checked single-process output as the reference for both launches.
        set_tests_properties(miaow_example_10_model_coupling PROPERTIES
            FIXTURES_SETUP model_coupling_reference)
        add_executable(miaow_distributed_model_coupling
            "${PROJECT_SOURCE_DIR}/tests/distributed_model_coupling.cpp")
        target_link_libraries(miaow_distributed_model_coupling PRIVATE
            miaow miaow_model_coupling_model nlohmann_json::nlohmann_json)
        add_dependencies(miaow_distributed_model_coupling miaow_model_coupling_checks)

        foreach(count IN ITEMS 2 3)
            add_test(NAME miaow_distributed_model_coupling_${count}
                COMMAND "${PRTERUN_EXECUTABLE}" --map-by :OVERSUBSCRIBE -n ${count}
                    $<TARGET_FILE:miaow_distributed_model_coupling>
                    "${CMAKE_CURRENT_BINARY_DIR}/regression-output/miaow_example_10_model_coupling")
            set_tests_properties(miaow_distributed_model_coupling_${count} PROPERTIES
                FIXTURES_REQUIRED model_coupling_reference
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                LABELS "distributed;external_model" PROCESSORS ${count} TIMEOUT 90)
        endforeach()
    endif()
endif()
