Building, testing, and installation
===================================

Prerequisites
-------------

MIAOW requires `CMake <https://cmake.org/>`_ 3.28 or newer, a C++20 compiler, and a Fortran compiler. The CAF, JSON, and Boost provider options specify where CMake obtains these dependencies: from packages already installed on the system, by fetching and building them from source, or by trying the system first and fetching them if necessary. Boost is needed only when building the job record checker. See :ref:`build-options` for a description of the available provider settings.

On Ubuntu, the required compiler and build tools can be installed with the following command:

.. code-block:: sh

   sudo apt-get install build-essential cmake gfortran

On macOS with `Homebrew <https://brew.sh/>`_, the required compiler and build tools can be installed using the following commands:

.. code-block:: sh

   sudo xcode-select --install  # if Apple's Command Line Tools are not installed
   brew install cmake gcc

Repository development build
----------------------------

The repository can be configured and built with the following commands:

.. code-block:: sh

   cmake -S . -B build
   cmake --build build

The project's CI checks C and C++ formatting with clang-format 15. Run ``scripts/format.sh --check`` locally, or ``scripts/format.sh`` to apply formatting. The script uses ``clang-format-15`` by default. Set ``CLANG_FORMAT`` to the path of your clang-format 15 executable if it has a different name.

CI also uses clang-tidy 23.1.4 to check for dangling views such as ``std::string_view`` and ``std::span``, use after move, unnamed RAII objects such as lock guards that release immediately, and ineffective moves. To run the same checks from the repository root after building:

.. code-block:: sh

   run-clang-tidy.py -p build -header-filter="^$PWD/(include/miaow|src/|examples/|tests/)" \
       "^$PWD/(src|examples|tests)/.*\.cpp$"

Standalone single-configuration builds default to ``Release``. Select another build type with, for example, ``-DCMAKE_BUILD_TYPE=Debug``; existing non-empty cached choices are preserved. The default CMake preset also selects ``Release``. With a multi-configuration generator, select the configuration when building, for example with ``cmake --build build --config Release``.

``CITATION.cff`` is the single source for the software version. Use ``version: "0.3.0-dev"`` during development and ``version: "0.3.0"`` for a release; CMake extracts ``0.3.0`` and automatically reconfigures when the citation file changes.

With ``BUILD_TESTING=ON`` (the default), CMake builds a Boost.Test checker for each enabled regression workload, the lifecycle and BMI dispatch test drivers, and the seven examples required by the standard regression suite: ``00_hello``, ``01_heat``, ``03_dynamic_bmi``, ``04_workflow``, ``07_job_controller``, ``09_bmi_operations``, and ``10_model_coupling``. Their tests are registered even with ``BUILD_EXAMPLES=OFF``. Tests that launch subprocesses, including the dynamic BMI example and subprocess shutdown tests, require ``MIAOW_USE_PMIX=ON`` and ``prterun``. See :ref:`build-options` for the components built in each configuration, and :ref:`building-examples` to select additional examples.

Run the tests enabled in the current build with the following command:

.. code-block:: sh

   ctest --test-dir build --no-tests=error --output-on-failure

A single test can be selected by name with the following command:

.. code-block:: sh

   ctest --test-dir build -R <test_name> --no-tests=error --output-on-failure

PMIx and PRRTE
--------------

To build the :ref:`distributed-runtime` support, make the PMIx client library available through ``pkg-config``. The installed CMake package also looks up PMIx when built with this option. On macOS, ``brew install prrte`` installs PMIx and the ``prterun`` launcher. With testing enabled, CMake registers the distributed and subprocess tests when it finds ``prterun``.

The ``pmix`` preset enables ``MIAOW_USE_PMIX`` in ``build/pmix``. It inherits the default build settings and keeps its CMake cache separate from the default build.

.. code-block:: sh

   cmake --preset pmix
   cmake --build --preset pmix
   ctest --preset pmix -L 'distributed|subprocess'

CTest runs ``miaow_example_10_model_coupling`` first to generate the single-process reference. The distributed coupling tests compare all 150 temperatures and both final model times against that output and check the recorded ranks. With two processes, automatic placement uses ranks 0 and 1. With three processes, the first job launches isolated units on ranks 1 and 2 before any other job connects them. The tests repeat the coupling directly on those ranks and check that automatic placement uses ranks 0 and 1, then 2 and 0. Separate transfers check that a null output reaches the consumer across ranks, between children on one rank, and between isolated and in-process units.

Launch a distributed application with ``prterun -n 2 ./simulation`` or, on a cluster with the Slurm PMIx plugin, ``srun --mpi=pmix -n 2 ./simulation``. For Slurm, use a compatible site installation of PMIx. Reserve slots for the shared processes and each simultaneously live isolated child. The launcher must support dynamic PMIx jobs, termination requests, and completion notifications for isolated execution.

.. _building-examples:

Building examples
-----------------

``BUILD_TESTING=ON`` always includes the seven regression examples. ``BUILD_EXAMPLES=ON`` adds the examples selected by ``MIAOW_EXAMPLES``; overlapping selections are built once. To build the selected examples without the regression suite:

.. code-block:: sh

   cmake -S . -B build -DBUILD_TESTING=OFF -DBUILD_EXAMPLES=ON
   cmake --build build

Override the selected example set with a semicolon-separated ``MIAOW_EXAMPLES`` value, for example ``-DMIAOW_EXAMPLES="00_hello;01_heat"``. This selection supplements the required regression examples when testing is enabled. A normal ``cmake --build build`` builds every included example; use ``--target miaow_hello`` to narrow the build to that specific target.

Each model-backed example accepts a ``MIAOW_<MODEL_NAME>_MODEL_ROOT`` override. When the override is empty, CMake resolves the source beneath ``MIAOW_DEFAULT_MODEL_BASE_DIR``. If the resolved directory is missing and the example declares a Git repository and revision, CMake fetches the model into that directory. See :doc:`examples` for model-specific dependencies and options.

Regression tests
----------------

CI runs the regression tests without PMIx when a pull request is opened, reopened, or updated, and on pushes to ``main``. To run the same suite locally:

.. code-block:: sh

   cmake -S . -B build -DBUILD_TESTING=ON -DBUILD_EXAMPLES=OFF -DMIAOW_USE_PMIX=OFF
   cmake --build build
   ctest --test-dir build -L regression --no-tests=error --output-on-failure

With PMIx enabled, the distributed runtime job selects tests labelled ``distributed`` or ``subprocess``. The sanitizer job runs every test registered in the PMIx build, including the single-process regression tests. It enables AddressSanitizer and UndefinedBehaviorSanitizer for C++ and collects coverage for the framework sources under ``src/`` and the public MIAOW headers. After the instrumented tests pass, the job publishes HTML and Cobertura XML reports as the ``cpp-coverage`` artifact.

On GitHub, click **Actions**, select the **CI** workflow, and open the run for your pull request or commit. On the **Summary** page, look for **Overall coverage** and, on pull requests, **Diff Coverage**. For line-by-line details, click **cpp-coverage** under **Artifacts**, extract the ZIP file, and open ``index.html`` in your browser.

The instrumented job collects separate AddressSanitizer and LeakSanitizer reports from test processes and subprocess workers. An AddressSanitizer error or leak report fails the job even if CTest passes. When the job fails, any reports are available in the ``sanitizer-reports`` artifact.

CTest runs Boost.Test checkers using the example and driver job builders and workflow controllers. Numerical assertions inspect values returned by the controller in ``JobRecord::output_`` or values captured by ``TaskOutputObserver`` from ``job.output(task_id)`` during finalization. Report assertions inspect ``job_<job_id>.json``. JSON cases in ``tests/cases`` define inputs, expected failures, and runtime options. The workflow checker observes controller finalization and returned output, then applies the shared job-record checks to child jobs captured from completion callbacks.

Tests cover BMI execution, unit removal and replacement, and callback delivery. Lifecycle coverage includes both callback policies and execution with one or two workers.

Default example success tests
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Examples run with their default inputs.

.. list-table::
   :header-rows: 1
   :widths: 34 28 38
   :class: regression-tests

   * - CTest name
     - Code executed
     - Expected result
   * - `miaow_example_00_hello`_
     - `00_hello/hello.hpp`_

       Runs configurable greeting tasks with an in-process executor and checks diagnostics on copied records.
     - Task results 0 and 1 succeed with messages ``hello`` and ``hello again``; profile labels are ``greeting`` and ``message_1``. Fully populated summaries retain their format. Failed or missing results make ``all_tasks_succeeded()`` return false; mixed records display ``result unavailable`` for missing entries.
   * - `miaow_example_01_heat`_
     - `01_heat/heat.hpp`_

       Runs the C++ heat model with a statically linked BMI executor.
     - The statically linked C++ heat model completes 120 updates to its configured 20-second end time; its returned task result succeeds
   * - `miaow_example_03_dynamic_bmi`_
     - `03_dynamic_bmi/dynamic_bmi.hpp`_

       Submits in-process and subprocess runs for the C++ and Fortran heat-model plugins.
     - All four heat tasks succeed after 40 updates to 10 seconds; each plugin uses distinct task executor IDs for in-process and subprocess execution
   * - `miaow_example_04_workflow`_
     - `04_workflow/workflow.hpp`_

       Submits two jobs with six sequential sleep tasks each.
     - Both child completion callbacks run before the workflow finishes; each job completes all six tasks successfully and in dependency order
   * - `miaow_example_07_job_controller`_
     - `07_job_controller/job_controller.hpp`_

       Requests Heron iterations until convergence or the iteration limit.
     - Starting from 1, three Heron estimates match 1.5, 17/12, and 577/408 within ``1e-14``; the final residual ``|x^2 - 2|`` is at most ``1e-5``
   * - `miaow_example_09_bmi_operations`_
     - `09_bmi_operations/bmi_operations.hpp`_

       Submits initialization, time queries, two updates, and finalization on one heat unit.
     - Seven tasks succeed on the same unit; model times match 0, 1/6, and 1/3 seconds within ``1e-14``
   * - `miaow_example_10_model_coupling`_
     - `10_model_coupling/model_coupling.hpp`_

       Transfers complete temperature snapshots between two retained heat models using explicit task dependencies.
     - All 22 tasks succeed, temperature fields match the heat stencil at each exchange, and both model clocks reach 0.75 seconds


Alternative example regression tests
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Successful example runs use JSON input overrides.

.. list-table::
   :header-rows: 1
   :widths: 34 28 38
   :class: regression-tests

   * - CTest name
     - Code executed
     - Expected result
   * - `miaow_example_00_hello_empty`_
     - `00_hello/hello.hpp`_

       Submits an empty job and checks diagnostics on a copy containing one missing result.
     - Submitting a job with an empty task list succeeds and writes ``job_0.json`` with an empty ``profile.tasks`` array. The empty record satisfies ``all_tasks_succeeded()``; the copy returns false and displays ``result unavailable`` in its summary.
   * - `miaow_example_03_dynamic_bmi_zero_tolerance`_
     - `03_dynamic_bmi/dynamic_bmi.hpp`_

       Submits in-process and subprocess runs for the C++ and Fortran heat-model plugins.
     - With zero clock tolerance, all four tasks succeed after forty 0.25-second updates reach 10 seconds exactly
   * - `miaow_example_03_dynamic_bmi_zero_duration`_
     - `03_dynamic_bmi/dynamic_bmi.hpp`_

       Submits in-process and subprocess runs for the C++ and Fortran heat-model plugins.
     - With initial and end times both zero, all four tasks succeed with zero updates
   * - `miaow_example_07_job_controller_small_values`_
     - `07_job_controller/job_controller.hpp`_

       Requests Heron iterations until convergence or the iteration limit.
     - For radicand ``2e-16``, returned estimates match ``1e-8 * [1.5, 17/12, 577/408]`` within ``1e-14`` relative error; the final residual is positive and at most ``1e-21``


Example failure and recovery tests
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Examples exercise invalid inputs, deadlines, failed tasks, and recovery.

.. list-table::
   :header-rows: 1
   :widths: 34 28 38
   :class: regression-tests

   * - CTest name
     - Code executed
     - Expected result
   * - `miaow_example_00_hello_missing_message`_
     - `00_hello/hello.hpp`_

       Submits a task without a message followed by a valid greeting, using one task slot.
     - With one concurrent task slot, an operation without a message fails; the following unit's operation succeeds with message ``recovered``
   * - `miaow_example_00_hello_unknown_executor`_
     - `00_hello/hello.hpp`_

       Submits greetings using an unregistered executor and a valid executor.
     - A unit selecting unregistered executor 999 fails during activation; the default controller fails the job and no job record is saved
   * - `miaow_example_00_hello_duplicate_feature_id`_
     - `00_hello/hello.hpp`_

       Attempts to declare two greeting units with the same ``feature_id=greeting``.
     - Declaring two units with ``feature_id=greeting`` produces a duplicate unit-label error; no job record is saved
   * - `miaow_example_00_hello_feature_id_slash`_
     - `00_hello/hello.hpp`_

       Uses a greeting feature label containing a forward slash.
     - A unit with ``feature_id=greeting/1`` is rejected for containing a path separator; no job record is saved
   * - `miaow_example_00_hello_feature_id_backslash`_
     - `00_hello/hello.hpp`_

       Uses a greeting feature label containing a backslash.
     - A unit whose feature ID contains a backslash is rejected for containing a path separator; no job record is saved
   * - `miaow_example_00_hello_task_timeout`_
     - `00_hello/hello.hpp`_

       Runs a 2.5-second greeting with a 1-second task deadline.
     - A 2.5-second operation exceeds its 1-second deadline; the default controller fails the job with ``request_timeout`` and saves no job record. Shutdown waits for the native call to return
   * - `miaow_example_00_hello_job_timeout`_
     - `00_hello/hello.hpp`_

       Queues two 2.5-second greetings with one task slot and a 1-second job deadline.
     - A 1-second job timeout marks the active 2.5-second task and a queued task failed; the queued record retains its target, has no dispatch offset, and has a zero run time
   * - `miaow_example_00_hello_invalid_max_active_tasks_per_job`_
     - `00_hello/hello.hpp`_

       Passes ``--max_active_tasks_per_job 0`` to the greeting example.
     - ``--max_active_tasks_per_job 0`` reports ``requires a positive integer``; no job record is saved
   * - `miaow_example_00_hello_invalid_task_timeout`_
     - `00_hello/hello.hpp`_

       Passes ``--task_request_timeout 0`` to the greeting example.
     - ``--task_request_timeout 0`` reports ``requires a positive integer``; no job record is saved
   * - `miaow_example_00_hello_invalid_job_timeout`_
     - `00_hello/hello.hpp`_

       Passes ``--job_request_timeout 0`` to the greeting example.
     - ``--job_request_timeout 0`` reports ``requires a positive integer``; no job record is saved
   * - `miaow_example_03_dynamic_bmi_missing_cpp_plugin`_
     - `03_dynamic_bmi/dynamic_bmi.hpp`_

       Submits four plugin tasks with a missing C++ plugin path and a valid Fortran plugin path.
     - A nonexistent C++ plugin path fails both C++ tasks; both Fortran tasks use a valid plugin path and succeed after 40 updates
   * - `miaow_example_03_dynamic_bmi_missing_fortran_plugin`_
     - `03_dynamic_bmi/dynamic_bmi.hpp`_

       Submits four plugin tasks with a missing Fortran plugin path and a valid C++ plugin path.
     - A nonexistent Fortran plugin path fails both Fortran tasks; both C++ tasks use a valid plugin path and succeed after 40 updates
   * - `miaow_example_03_dynamic_bmi_invalid_tolerance`_
     - `03_dynamic_bmi/dynamic_bmi.hpp`_

       Sets a 1-second clock tolerance for heat models with a 0.25-second time step.
     - A 1-second clock tolerance exceeds half the 0.25-second time step; all four tasks fail with zero updates
   * - `miaow_example_03_dynamic_bmi_negative_tolerance`_
     - `03_dynamic_bmi/dynamic_bmi.hpp`_

       Sets a clock tolerance of -1 second for all four plugin tasks.
     - A clock tolerance of -1 second fails validation; all four tasks fail with zero updates
   * - `miaow_example_03_dynamic_bmi_tolerance_boundary`_
     - `03_dynamic_bmi/dynamic_bmi.hpp`_

       Sets clock tolerance to half the 0.25-second model time step.
     - A clock tolerance of 0.125 seconds equals half the 0.25-second time step; all four tasks fail with zero updates
   * - `miaow_example_03_dynamic_bmi_overshoot`_
     - `03_dynamic_bmi/dynamic_bmi.hpp`_

       Sets the model end time to 0.1 seconds with a 0.25-second time step.
     - With end time 0.1 seconds, all four tasks fail after one 0.25-second update with ``update passed the end time``
   * - `miaow_example_07_job_controller_non_convergence`_
     - `07_job_controller/job_controller.hpp`_

       Limits the Heron controller to one iteration.
     - With the iteration limit set to 1, the controller reports non-convergence after its first iteration; the program exits with code 1 and saves no job record


Tests using dedicated drivers
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Distributed execution and installation
""""""""""""""""""""""""""""""""""""""

.. list-table::
   :header-rows: 1
   :widths: 34 28 38
   :class: regression-tests

   * - CTest name
     - Code executed
     - Expected result
   * - `miaow_distributed_runtime`_
     - `distributed_runtime.cpp`_

       Starts two processes through PRRTE and waits for shutdown on rank 1.
     - Both runtimes report two processes and their PMIx ranks. Only rank 0 identifies itself as coordinator.
   * - `miaow_distributed_model_coupling_2`_
     - `distributed_model_coupling.cpp`_

       Couples two heat models with automatic placement. Passes null outputs between ranks and between isolated units on the same rank or different ranks. Executes the same cached BMI program twice on rank 1.
     - The models run on ranks 0 and 1. All 150 temperatures and both model times match the single-process output. Each consumer receives the null value. The executor receives the instructions only on the first execution.
   * - `miaow_distributed_model_coupling_3`_
     - `distributed_model_coupling.cpp`_

       Couples isolated models on ranks 1 and 2, transfers null outputs between isolated and in-process units in both directions, and repeats the coupling in-process.
     - Both consumers receive null. The next two jobs use ranks 0 and 1, then 2 and 0. Every coupling job matches the single-process temperatures and model times.
   * - `miaow_installed_package`_
     - `installed_package/main.cpp`_

       Builds a separate application against the installed package and calls ``get_current_time`` on the installed BMI worker before initialization.
     - The task fails with the BMI error that the model is not initialized.
   * - `miaow_example_06_fuse_bmi`_
     - `06_fuse_bmi/main.cpp`_

       Runs the optional FUSE example with one generated parameter set and one task slot.
     - The Fortran BMI subprocess completes the model run successfully.

Workflow checker
""""""""""""""""

These cases use ``tests/workflow_record_checks.cpp`` and share the ``miaow_workflow_checks`` executable with the default two-job workflow test. Each CTest entry selects one Boost.Test case.

.. list-table::
   :header-rows: 1
   :widths: 34 28 38
   :class: regression-tests

   * - CTest name
     - Code executed
     - Expected result
   * - `miaow_workflow_shutdown_with_active_and_queued_roots`_
     - `workflow_record_checks.cpp`_

       Holds the only CAF scheduler thread inside an active workflow controller, queues another root job and workflow, and destroys the runtime on a separate thread after all submission calls return. Promise-based signals establish the execution order without timing sleeps.
     - All three application futures throw ``std::runtime_error("Runtime shutdown")`` before the controller is released and the teardown thread is joined.
   * - `miaow_workflow_nested_completion`_
     - `workflow_record_checks.cpp`_

       Submits an empty child workflow from a parent workflow and observes both controllers with ``WorkflowRecordChecker``.
     - Both controllers finalize, the parent receives one child ``WorkflowRecord``, and the child and root records contain their respective controllers' final output. Both controllers use the default null output.
   * - `miaow_workflow_nested_failure`_
     - `workflow_record_checks.cpp`_

       Runs a child workflow that throws while a sibling job is active.
     - The sibling job finishes and saves its record before the parent handle reports the child's error.
   * - `miaow_workflow_output_retention`_
     - `workflow_record_checks.cpp`_

       Runs the same job-producing workflow in two successive ``Runtime`` instances using one output root.
     - The second runtime writes to ``run_1``. The first run's record in ``run_0`` remains unchanged.

To build and run these cases and the default workflow test:

.. code-block:: sh

   cmake --build build --target miaow_workflow_checks
   ctest --test-dir build -R '^miaow_(example_04_workflow|workflow_.*)$' --no-tests=error --output-on-failure


BMI task dispatch driver
""""""""""""""""""""""""

These cases use ``tests/bmi_task_dispatch.hpp``. The five execution paths are a statically linked C++ model, C++ and Fortran plugins in-process, and C++ and Fortran plugins in subprocesses.

The initialization and finalization failure cases use a custom exception in the static test model. Its destructor records whether the model is still alive, and the checker requires exception destruction before model destruction. This checks the lifetime ordering needed to keep plugin exception code available.

.. list-table::
   :header-rows: 1
   :widths: 34 28 38
   :class: regression-tests

   * - CTest name
     - Code executed
     - Expected result
   * - `miaow_bmi_task_dispatch`_
     - `bmi_task_dispatch.hpp`_

       Submits an unsupported operation, then a valid run, on each of five BMI execution paths.
     - Five execution paths each reject an unknown operation and then complete a valid run after 40 updates
   * - `miaow_bmi_values`_
     - `bmi_task_dispatch.hpp`_

       Transfers a 25-element temperature field across five BMI execution paths and writes integer values to both Fortran models.
     - Field values match each model’s precision. Both integer reads return 42. Three invalid writes fail, their dependent reads never dispatch, and all five models finalize.
   * - `miaow_bmi_cached_sequence`_
     - `bmi_task_dispatch.hpp`_

       Runs a cached BMI program twice in a subprocess with different input slices. The program writes a temperature field and reads selected indices from the C++ heat model.
     - The returned values match the written field in the supplied index order.
   * - `miaow_bmi_static_lifecycle`_
     - `bmi_task_dispatch.hpp`_

       Rejects invalid lifecycle operations on one static heat model, then finalizes and reinitializes it.
     - Updates outside an initialized session, duplicate initialization, and a complete run during a session fail; the active clock is preserved, and a fresh session starts at zero
   * - `miaow_bmi_dynamic_cpp_lifecycle`_
     - `bmi_task_dispatch.hpp`_

       Runs the lifecycle sequence with an in-process C++ plugin.
     - The same lifecycle guards hold; rejected operations preserve time 0.25 seconds, and reinitialization starts at zero
   * - `miaow_bmi_dynamic_fortran_lifecycle`_
     - `bmi_task_dispatch.hpp`_

       Runs the lifecycle sequence with an in-process Fortran plugin.
     - The same lifecycle guards hold; rejected operations preserve time 0.25 seconds, and reinitialization starts at zero
   * - `miaow_bmi_subprocess_cpp_lifecycle`_
     - `bmi_task_dispatch.hpp`_

       Runs the lifecycle sequence with a C++ plugin in a persistent subprocess.
     - Model time persists between tasks; rejected operations preserve time 0.25 seconds, and reinitialization starts at zero
   * - `miaow_bmi_subprocess_fortran_lifecycle`_
     - `bmi_task_dispatch.hpp`_

       Runs the lifecycle sequence with a Fortran plugin in a persistent subprocess.
     - Model time persists between tasks; rejected operations preserve time 0.25 seconds, and reinitialization starts at zero
   * - `miaow_bmi_initialize_failure`_
     - `bmi_task_dispatch.hpp`_

       Makes the first instance of a controllable static heat model throw from ``Initialize()``.
     - The failed initialization destroys the exception before releasing the model, without finalization. Updates, queries, and finalization report no initialized model; a fresh session works and is finalized and destroyed once.
   * - `miaow_bmi_update_failure`_
     - `bmi_task_dispatch.hpp`_

       Makes the first instance of a controllable static heat model throw from ``Update()``.
     - Updates and queries remain blocked until finalization, a fresh session works, and each model is finalized and destroyed once. The existing job record checker verifies the task results and per-model counts collected after unit shutdown.
   * - `miaow_bmi_get_current_time_failure`_
     - `bmi_task_dispatch.hpp`_

       Makes the first instance of the same test model throw from ``GetCurrentTime()``.
     - Both updates and time queries remain blocked until finalization, with no additional model calls. A fresh model updates and reports time 0.25 seconds, and both instances are finalized and destroyed once.
   * - `miaow_bmi_finalize_failure`_
     - `bmi_task_dispatch.hpp`_

       Makes the first instance of the same test model throw from ``Finalize()``.
     - The failed finalization destroys the exception before releasing the model; subsequent operations report no initialized model. Reinitialization succeeds, the failed instance is never finalized again, and unit shutdown finalizes only the second instance.
   * - `miaow_bmi_repeated_run_concurrent`_
     - `bmi_task_dispatch.hpp`_

       Submits two successive runs per unit across five BMI execution paths.
     - With three task slots, each of the five units completes two successful runs of 40 updates.


Simulation unit lifecycle driver
""""""""""""""""""""""""""""""""

These cases use ``tests/simulation_unit_lifecycle.hpp``. In the four removal cases, a second unit queues a sum that adds 10 to the target unit's final counter value of 2. The controller requests removal twice, then tries to add another increment to the target and the same sum to the second unit. The job rejects both submissions. The second unit keeps its ID and counter state.

In the four dependency cases, task 5 fails. Tasks 6 and 7 fail without dispatch, and the controller submits recovery work. Each task is reported once and no unit fails.

.. list-table::
   :header-rows: 1
   :widths: 34 28 38
   :class: regression-tests

   * - CTest name
     - Code executed
     - Expected result
   * - `miaow_simulation_unit_removal_with_queued_work`_
     - `simulation_unit_lifecycle.hpp`_

       Runs the removal case with one task slot and asynchronous callbacks.
     - The accepted sum returns 12. Each task is reported once with no unit failures.
   * - `miaow_simulation_unit_removal_with_queued_work_concurrent`_
     - `simulation_unit_lifecycle.hpp`_

       Runs the removal case with two task slots and asynchronous callbacks.
     - The accepted sum returns 12. Each task is reported once with no unit failures.
   * - `miaow_simulation_unit_removal_with_queued_work_batch_synchronous`_
     - `simulation_unit_lifecycle.hpp`_

       Runs the removal case with one task slot and batch-synchronous callbacks.
     - The accepted sum returns 12. One callback reports all five tasks with no unit failures.
   * - `miaow_simulation_unit_removal_with_queued_work_batch_synchronous_concurrent`_
     - `simulation_unit_lifecycle.hpp`_

       Runs the removal case with two task slots and batch-synchronous callbacks.
     - The accepted sum returns 12. One callback reports all five tasks with no unit failures.
   * - `miaow_simulation_unit_replacement_after_failure`_
     - `simulation_unit_lifecycle.hpp`_

       Injects executor-construction failure, replaces the unit, and continues work.
     - With one task slot and asynchronous callbacks, dispatched and queued target tasks fail once with one unit-failure report; the replacement reuses the label with a new ID and fresh state, while the other unit retains its ID and state.
   * - `miaow_simulation_unit_replacement_after_failure_concurrent`_
     - `simulation_unit_lifecycle.hpp`_

       Injects executor-construction failure, replaces the unit, and continues work.
     - With two task slots and asynchronous callbacks, dispatched and queued target tasks fail once with one unit-failure report; the replacement reuses the label with a new ID and fresh state, while the other unit retains its ID and state.
   * - `miaow_simulation_unit_replacement_after_failure_batch_synchronous`_
     - `simulation_unit_lifecycle.hpp`_

       Injects executor-construction failure, replaces the unit, and continues work.
     - With one task slot, the first batch callback reports two failed tasks, one successful task, and one unit failure; the second reports three successful tasks and no unit failures.
   * - `miaow_simulation_unit_replacement_after_failure_batch_synchronous_concurrent`_
     - `simulation_unit_lifecycle.hpp`_

       Injects executor-construction failure, replaces the unit, and continues work.
     - With two task slots, the first batch callback reports two failed tasks, one successful task, and one unit failure; the second reports three successful tasks and no unit failures.
   * - `miaow_simulation_unit_task_dependencies`_
     - `simulation_unit_lifecycle.hpp`_

       Runs the dependency graph with one slot and asynchronous callbacks.
     - Task 2 increments the counter before task 3. The first sum of two outputs is 12 and the recovery sum is 16.
   * - `miaow_simulation_unit_task_dependencies_concurrent`_
     - `simulation_unit_lifecycle.hpp`_

       Runs the dependency graph with two slots and asynchronous callbacks.
     - Task 3 finishes before task 2. The first sum of two outputs is 13 and the recovery sum is 17.
   * - `miaow_simulation_unit_task_dependencies_batch_synchronous`_
     - `simulation_unit_lifecycle.hpp`_

       Runs the dependency graph with one slot and batch-synchronous callbacks.
     - Task 2 increments the counter before task 3. The first sum of two outputs is 12 and the recovery sum is 16.
   * - `miaow_simulation_unit_task_dependencies_batch_synchronous_concurrent`_
     - `simulation_unit_lifecycle.hpp`_

       Runs the dependency graph with two slots and batch-synchronous callbacks.
     - Task 3 finishes before task 2. The first sum of two outputs is 13 and the recovery sum is 17.
   * - `miaow_simulation_unit_release_after`_
     - `simulation_unit_lifecycle.hpp`_

       Sends one task's output to two consumers and schedules its release with ``producer.release_after({first, second})``.
     - Both consumers receive the original value. The controller reads it in the last consumer's completion callback and returns it in ``JobRecord::output_``. At finalization, ``job.output(producer)`` is null and the producer's ``TaskRecord`` retains its success status.
   * - `miaow_simulation_unit_release_after_first_consumer`_
     - `simulation_unit_lifecycle.hpp`_

       Queues two consumers of the same output with one task slot and asynchronous callbacks. The second depends on the first. The job schedules release with ``producer.release_after(first)``.
     - The first consumer returns 1. The second fails before dispatch with a dependency error reporting that the output was released. At finalization, ``job.output(producer)`` is null.
   * - `miaow_simulation_unit_executor_reports_receiver_down`_
     - `simulation_unit_lifecycle.hpp`_

       Queues two independent tasks on one simulation unit with one task slot. The executor returns ``caf::sec::request_receiver_down`` for the first task.
     - The first task fails. The same unit executes the queued increment successfully.
   * - `miaow_subprocess_launch_failure`_
     - `simulation_unit_lifecycle.hpp`_

       Submits a task to a missing worker executable, followed by work on an independent unit, with one task slot.
     - The first task records a launch failure. The independent task gets the task slot and succeeds.
   * - `miaow_subprocess_startup_timeout`_
     - `simulation_unit_lifecycle.hpp`_ and `delayed_subprocess.sh`_

       Sets a one-second startup deadline and launches a child that sleeps for three seconds without registering.
     - The first task reports a startup timeout and a termination request. An independent unit then uses the only task slot successfully.
   * - `miaow_subprocess_shutdown_within_grace`_
     - `simulation_unit_lifecycle.hpp`_ and `subprocess_shutdown_worker.cpp`_

       Reopens a locked file after the child completes its first task. The second task times out and the child completes cleanup within the shutdown grace period.
     - The parent reacquires the lock while the child is alive. The child exits normally and writes its cleanup marker. The active and queued tasks fail once with one unit-failure report, the queued task never dispatches, new work on the failed unit is rejected, and the task slot becomes available only after the child is reaped.
   * - `miaow_subprocess_shutdown_grace_expired`_
     - `simulation_unit_lifecycle.hpp`_ and `subprocess_shutdown_worker.cpp`_

       Reopens a locked file after the child completes its first task. The second task times out and cleanup exceeds the shutdown grace period.
     - The parent reacquires the lock while the child is alive. PMIx terminates the child during cleanup. The timeout remains the failure cause, the child is reaped, queued work never dispatches, and the independent unit can then use the task slot.
   * - `miaow_subprocess_shutdown_forced`_
     - `simulation_unit_lifecycle.hpp`_ and `subprocess_shutdown_worker.cpp`_

       Runs a single configuration task with a shutdown grace period of zero.
     - The task succeeds. MIAOW requests immediate termination of the subprocess at shutdown and retains both stdout and stderr logs.


.. _miaow_distributed_runtime: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/CMakeLists.txt
.. _distributed_runtime.cpp: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/distributed_runtime.cpp
.. _miaow_installed_package: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/installed_package/CMakeLists.txt
.. _installed_package/main.cpp: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/installed_package/main.cpp
.. _miaow_example_06_fuse_bmi: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/06_fuse_bmi/CMakeLists.txt
.. _06_fuse_bmi/main.cpp: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/06_fuse_bmi/main.cpp
.. _miaow_bmi_values: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/bmi_values.json
.. _miaow_simulation_unit_task_dependencies: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_task_dependencies.json
.. _miaow_simulation_unit_task_dependencies_concurrent: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_task_dependencies_concurrent.json
.. _miaow_simulation_unit_task_dependencies_batch_synchronous: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_task_dependencies_batch_synchronous.json
.. _miaow_simulation_unit_task_dependencies_batch_synchronous_concurrent: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_task_dependencies_batch_synchronous_concurrent.json
.. _miaow_distributed_model_coupling_2: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/10_model_coupling/CMakeLists.txt
.. _distributed_model_coupling.cpp: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/distributed_model_coupling.cpp
.. _miaow_distributed_model_coupling_3: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/10_model_coupling/CMakeLists.txt
.. _miaow_subprocess_startup_timeout: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/subprocess_startup_timeout.json
.. _delayed_subprocess.sh: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/delayed_subprocess.sh
.. _miaow_example_00_hello: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/00_hello/CMakeLists.txt
.. _00_hello/hello.hpp: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/00_hello/hello.hpp
.. _miaow_example_01_heat: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/01_heat/CMakeLists.txt
.. _01_heat/heat.hpp: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/01_heat/heat.hpp
.. _miaow_example_03_dynamic_bmi: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/03_dynamic_bmi/CMakeLists.txt
.. _03_dynamic_bmi/dynamic_bmi.hpp: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/03_dynamic_bmi/dynamic_bmi.hpp
.. _miaow_example_04_workflow: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/04_workflow/CMakeLists.txt
.. _04_workflow/workflow.hpp: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/04_workflow/workflow.hpp
.. _miaow_workflow_shutdown_with_active_and_queued_roots: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/04_workflow/CMakeLists.txt
.. _miaow_workflow_nested_completion: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/04_workflow/CMakeLists.txt
.. _miaow_workflow_nested_failure: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/04_workflow/CMakeLists.txt
.. _miaow_workflow_output_retention: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/04_workflow/CMakeLists.txt
.. _workflow_record_checks.cpp: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/workflow_record_checks.cpp
.. _miaow_example_07_job_controller: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/07_job_controller/CMakeLists.txt
.. _07_job_controller/job_controller.hpp: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/07_job_controller/job_controller.hpp
.. _miaow_example_09_bmi_operations: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/09_bmi_operations/CMakeLists.txt
.. _09_bmi_operations/bmi_operations.hpp: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/09_bmi_operations/bmi_operations.hpp
.. _miaow_example_10_model_coupling: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/10_model_coupling/CMakeLists.txt
.. _10_model_coupling/model_coupling.hpp: https://github.com/uofs-simlab/miaow-framework/blob/main/examples/10_model_coupling/model_coupling.hpp
.. _miaow_example_00_hello_empty: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/hello_empty.json
.. _miaow_example_03_dynamic_bmi_zero_tolerance: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/dynamic_zero_tolerance.json
.. _miaow_example_03_dynamic_bmi_zero_duration: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/dynamic_zero_duration.json
.. _miaow_example_07_job_controller_small_values: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/controller_small_values.json
.. _miaow_example_00_hello_missing_message: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/hello_missing_message.json
.. _miaow_example_00_hello_unknown_executor: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/hello_unknown_executor.json
.. _miaow_example_00_hello_duplicate_feature_id: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/hello_duplicate_feature_id.json
.. _miaow_example_00_hello_feature_id_slash: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/hello_feature_id_slash.json
.. _miaow_example_00_hello_feature_id_backslash: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/hello_feature_id_backslash.json
.. _miaow_example_00_hello_task_timeout: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/hello_task_timeout.json
.. _miaow_example_00_hello_job_timeout: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/hello_job_timeout.json
.. _miaow_example_00_hello_invalid_max_active_tasks_per_job: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/hello_invalid_max_active_tasks_per_job.json
.. _miaow_example_00_hello_invalid_task_timeout: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/hello_invalid_task_timeout.json
.. _miaow_example_00_hello_invalid_job_timeout: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/hello_invalid_job_timeout.json
.. _miaow_example_03_dynamic_bmi_missing_cpp_plugin: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/dynamic_missing_cpp_plugin.json
.. _miaow_example_03_dynamic_bmi_missing_fortran_plugin: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/dynamic_missing_fortran_plugin.json
.. _miaow_example_03_dynamic_bmi_invalid_tolerance: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/dynamic_invalid_tolerance.json
.. _miaow_example_03_dynamic_bmi_negative_tolerance: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/dynamic_negative_tolerance.json
.. _miaow_example_03_dynamic_bmi_tolerance_boundary: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/dynamic_tolerance_boundary.json
.. _miaow_example_03_dynamic_bmi_overshoot: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/dynamic_overshoot.json
.. _miaow_example_07_job_controller_non_convergence: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/controller_non_convergence.json
.. _miaow_bmi_task_dispatch: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/dynamic_unknown_operation.json
.. _miaow_bmi_cached_sequence: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/bmi_cached_sequence.json
.. _miaow_bmi_static_lifecycle: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/bmi_static_lifecycle.json
.. _miaow_bmi_initialize_failure: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/bmi_initialize_failure.json
.. _miaow_bmi_update_failure: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/bmi_update_failure.json
.. _miaow_bmi_get_current_time_failure: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/bmi_get_current_time_failure.json
.. _miaow_bmi_finalize_failure: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/bmi_finalize_failure.json
.. _miaow_bmi_dynamic_cpp_lifecycle: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/bmi_dynamic_cpp_lifecycle.json
.. _miaow_bmi_dynamic_fortran_lifecycle: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/bmi_dynamic_fortran_lifecycle.json
.. _miaow_bmi_subprocess_cpp_lifecycle: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/bmi_subprocess_cpp_lifecycle.json
.. _miaow_bmi_subprocess_fortran_lifecycle: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/bmi_subprocess_fortran_lifecycle.json
.. _bmi_task_dispatch.hpp: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/bmi_task_dispatch.hpp
.. _miaow_bmi_repeated_run_concurrent: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/dynamic_repeated_run_concurrent.json
.. _miaow_simulation_unit_removal_with_queued_work: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_removal_with_queued_work.json
.. _simulation_unit_lifecycle.hpp: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/simulation_unit_lifecycle.hpp
.. _miaow_simulation_unit_release_after: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_release_after.json
.. _miaow_simulation_unit_release_after_first_consumer: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_release_after_first_consumer.json
.. _miaow_simulation_unit_executor_reports_receiver_down: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_executor_reports_receiver_down.json
.. _miaow_subprocess_launch_failure: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/subprocess_launch_failure.json
.. _subprocess_shutdown_worker.cpp: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/subprocess_shutdown_worker.cpp
.. _miaow_subprocess_shutdown_within_grace: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/subprocess_shutdown_within_grace.json
.. _miaow_subprocess_shutdown_grace_expired: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/subprocess_shutdown_grace_expired.json
.. _miaow_subprocess_shutdown_forced: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/subprocess_shutdown_forced.json
.. _miaow_simulation_unit_removal_with_queued_work_concurrent: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_removal_with_queued_work_concurrent.json
.. _miaow_simulation_unit_removal_with_queued_work_batch_synchronous: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_removal_with_queued_work_batch_synchronous.json
.. _miaow_simulation_unit_removal_with_queued_work_batch_synchronous_concurrent: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_removal_with_queued_work_batch_synchronous_concurrent.json
.. _miaow_simulation_unit_replacement_after_failure: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_replacement_after_failure.json
.. _miaow_simulation_unit_replacement_after_failure_concurrent: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_replacement_after_failure_concurrent.json
.. _miaow_simulation_unit_replacement_after_failure_batch_synchronous: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_replacement_after_failure_batch_synchronous.json
.. _miaow_simulation_unit_replacement_after_failure_batch_synchronous_concurrent: https://github.com/uofs-simlab/miaow-framework/blob/main/tests/cases/unit_replacement_after_failure_batch_synchronous_concurrent.json

Library installation build
--------------------------

The following example configures a build without tests and selects ``$HOME/.local`` as an example installation prefix. Any writable installation path can be supplied through ``CMAKE_INSTALL_PREFIX``:

.. code-block:: sh

   cmake -S . -B build \
       -DBUILD_TESTING=OFF \
       -DBUILD_EXAMPLES=OFF \
       -DCMAKE_INSTALL_PREFIX="$HOME/.local"

   cmake --build build
   cmake --install build

This configuration builds and installs the ``miaow`` C++ library, the ``iso_c_bmi`` Fortran BMI bridge, and the ``miaow_subprocess`` BMI worker executable.

Building MIAOW from source requires C++20 and Fortran compilers. The completed installation can be used by a C++-only project without enabling Fortran or requiring a Fortran compiler.

Using the installed package
^^^^^^^^^^^^^^^^^^^^^^^^^^^

In another project, define the executable or library that uses MIAOW and link it to the installed ``miaow::miaow`` target. For example, a minimal downstream ``CMakeLists.txt`` is:

.. code-block:: cmake

   cmake_minimum_required(VERSION 3.28...3.30)

   project(my_program LANGUAGES CXX)

   find_package(miaow CONFIG REQUIRED)

   add_executable(my_program main.cpp)
   target_link_libraries(my_program PRIVATE miaow::miaow)

The imported target supplies the installed MIAOW include directory, requests C++20, and links the required CAF, nlohmann/json, and procedural BMI bridge libraries. Source files can include ``miaow.hpp``, ``miaow_bmi.hpp``, and ``miaow_io.hpp`` as needed.

A custom subprocess worker is another executable linked against ``miaow::miaow``:

.. code-block:: cmake

   add_executable(my_worker worker.cpp)
   target_link_libraries(my_worker PRIVATE miaow::miaow)

When the selected installation prefix is outside CMake's normal search locations, the downstream configuration supplies the same path through ``CMAKE_PREFIX_PATH``:

.. code-block:: sh

   cmake -S . -B build -DCMAKE_PREFIX_PATH="$HOME/.local"
   cmake --build build

The MIAOW package locates the required CAF components and `nlohmann/json <https://json.nlohmann.me/>`_ when ``find_package(miaow)`` runs. Both packages must be discoverable through the system installation, ``CMAKE_PREFIX_PATH``, or the downstream project's CMake toolchain. Nlohmann/json supplies the return type of ``miaow::to_json()`` in ``miaow_io.hpp``. The installed procedural BMI bridge depends on a compatible Fortran runtime library, such as ``libgfortran`` when the bridge is built with GNU Fortran. This runtime library must remain available when an application that links to MIAOW runs, but compiling the downstream project does not require a Fortran compiler.

.. note::

   Configure ``CMAKE_INSTALL_PREFIX`` before building so ``bmi_subprocess_executable_path()`` can locate the installed worker. Changing only ``cmake --install build --prefix <path>`` does not update this lookup. For a relocated installation, supply the installed executable path as the last argument to ``registry.add_bmi_subprocess(backend, plugin_path, scheduler_policy, scheduler_threads, worker_path)``.

.. _build-options:

Build options
-------------

All top-level repository configurations build the following runtime components, which are installed by ``cmake --install``:

* ``miaow``: the static C++ library containing the runtime, job and unit APIs, and BMI task executors.
* ``iso_c_bmi``: the shared Fortran BMI bridge. It exposes C-compatible functions so MIAOW's C++ code can call Fortran BMI models, both in-process and in subprocesses.
* ``miaow_subprocess``: the built-in BMI worker executable. MIAOW starts it when a subprocess-backed unit first needs it and reuses it for that unit's tasks.

The standard regression suite is enabled when ``BUILD_TESTING`` is ``ON``, and builds the following additional programs:

* ``<target>_checks``: Boost.Test executables sharing the corresponding example or driver workload and its model linkage. They check numerical results in process and inspect the final report schema and controller observations.
* ``miaow_simulation_unit_lifecycle_driver``: the model-free workload driver for removal, failure recovery, callback delivery, and task dependencies.
* ``miaow_bmi_dispatch_driver``: the heat-model workload driver for operation failures, value transfers, and repeated runs across the five BMI execution paths.
* The ``00_hello``, ``01_heat``, ``03_dynamic_bmi``, ``04_workflow``, ``07_job_controller``, ``09_bmi_operations``, and ``10_model_coupling`` example programs, including the heat-model libraries and C++ and Fortran plugins needed by their tests.

The following top-level CMake options are available when building MIAOW:

.. list-table::
   :header-rows: 1
   :widths: 35 30 45

   * - Flag
     - Default
     - Description
   * - ``-DBUILD_TESTING``
     - ``ON``
     - Build and register the standard regression suite, including its checker, drivers, and required example programs, in a top-level repository build
   * - ``-DBUILD_EXAMPLES``
     - ``OFF``
     - Build the examples selected by ``MIAOW_EXAMPLES``; if ``BUILD_TESTING`` is also ``ON``, required regression examples are built even if not listed in ``MIAOW_EXAMPLES``
   * - ``-DMIAOW_EXAMPLES``
     - | ``00_hello;01_heat;``
       | ``03_dynamic_bmi;04_workflow;``
       | ``07_job_controller;``
       | ``09_bmi_operations;``
       | ``10_model_coupling``
     - Semicolon-separated list of examples selected by ``BUILD_EXAMPLES``; testing includes its required examples independently
   * - ``-DMIAOW_USE_PMIX``
     - ``OFF``
     - Enable distributed execution and subprocess launches through PMIx
   * - ``-DMIAOW_BOOST_PROVIDER``
     - ``auto``
     - Use ``system`` for a Boost CMake package, ``fetch`` to build Boost.Test from source, or ``auto`` to try the package first and fetch it if unavailable.
   * - ``-DMIAOW_BOOST_VERSION``
     - ``1.86.0``
     - Boost version used by the ``FetchContent`` fallback
   * - ``-DMIAOW_JSON_PROVIDER``
     - ``auto``
     - nlohmann/json provider: ``system``, ``fetch``, or ``auto``
   * - ``-DMIAOW_JSON_VERSION``
     - ``3.12.0``
     - nlohmann/json version used by ``find_package`` and ``FetchContent``
   * - ``-DMIAOW_CAF_PROVIDER``
     - ``auto``
     - CAF provider: ``system``, ``fetch``, or ``auto``
   * - ``-DMIAOW_CAF_VERSION``
     - ``1.1.0``
     - CAF version used by ``find_package`` and ``FetchContent``
   * - ``-DMIAOW_DEFAULT_MODEL_BASE_DIR``
     - ``${PROJECT_SOURCE_DIR}/third_party``
     - Default base directory where external model sources are resolved or fetched
   * - ``-DMIAOW_ISO_C_FORTRAN_BMI_ROOT``
     - empty
     - Optional explicit path to a valid local ``NOAA-OWP/iso_c_fortran_bmi`` checkout

When ``MIAOW_ISO_C_FORTRAN_BMI_ROOT`` is empty, CMake looks for ``iso_c_fortran_bmi`` under ``MIAOW_DEFAULT_MODEL_BASE_DIR`` and fetches it into that location if missing.

Provider values are interpreted as follows:

- ``system``: require ``find_package(...)`` to provide the dependency
- ``fetch``: skip ``find_package(...)`` and use ``FetchContent``
- ``auto``: try ``find_package(...)``, then use ``FetchContent`` if not found

Documentation build
-------------------

The generated API documentation uses `Doxygen <https://www.doxygen.nl/>`_ for C++ documentation-comment extraction and `Sphinx <https://www.sphinx-doc.org/>`_ with `Breathe <https://breathe.readthedocs.io/>`_ for HTML rendering. Architecture diagrams use Mermaid sources in ``docs/diagrams``, rendered by ``sphinxcontrib-mermaid``. Doxygen must be installed separately and available on ``PATH``.

The following commands create a dedicated Python environment and build the documentation:

.. code-block:: sh

   python3 -m venv docs/.venv
   docs/.venv/bin/pip install -r docs/requirements.txt
   docs/.venv/bin/sphinx-build -E -n -b html -d docs/_build/doctrees docs docs/_build/html

The generated HTML entry point is ``docs/_build/html/index.html``.
