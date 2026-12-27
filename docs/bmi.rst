BMI integration
===============

MIAOW runs models implementing the Basic Model Interface (BMI) either on the selected rank or in a subprocess launched by that rank. See :doc:`examples` for complete programs and :doc:`api` for configuration fields and function signatures.

BMI task lifecycle
------------------

``job.add_task(unit, "run", path)`` schedules a complete model run. The path names the model's initialization file. Supply a fourth argument to override the absolute clock tolerance in seconds. Each execution performs the following steps.

1. Construct or load a fresh BMI model and call ``Initialize(init_config)``.
2. Call ``Update()`` until the model reaches its end time.
3. Call ``Finalize()`` and release the model before reporting success.

Models manage their own forcing and scientific output. If a BMI call fails, the runner attempts to finalize a successfully initialized model before releasing it. Results report the number of completed updates.

A unit retains its executor across operations. Each ``run`` operation constructs a fresh model; model state does not persist between complete runs. Static and dynamic BMI executors, including the bundled subprocess worker, also support individual operations on a retained model, as described below.

For a model that accepts an empty initialization path, omit the path from ``initialize`` or ``run``. To override the tolerance without a file, use ``job.add_task(unit, "run", std::string{}, tolerance_seconds)``.

Static BMI model
----------------

Register the concrete C++ model type, declare a unit, and add its run operation:

.. code-block:: cpp

   miaow::TaskExecutorRegistry registry;
   const miaow::TaskExecutorId heat =
       registry.add<miaow::StaticBmiTaskExecutor<BmiHeat>>();
   miaow::Runtime runtime(registry);
   miaow::Job job;
   const miaow::SimulationUnitId unit = job.add_unit("heat", heat);
   job.add_task(unit, "run", heat_config);

   // Submit the job
   miaow::JobHandle job_handle = runtime.submit_job(std::move(job));

   // Wait for completion and retrieve the job record
   const miaow::JobRecord record = job_handle.get();

For concurrent independent runs, declare one unit per configuration using the same executor registration. Repeated tasks targeting one unit execute sequentially and reuse its executor.

Individual BMI operations
^^^^^^^^^^^^^^^^^^^^^^^^^

``StaticBmiTaskExecutor`` and ``DynamicBmiTaskExecutor`` inherit their operation handling and model ownership from ``BmiTaskExecutor``. Use ``job.add_task(unit, "initialize", path)`` to start a retained model with its initialization file. The same path works with ``run`` for a complete simulation.

Express required operation order with explicit dependencies, or submit each operation from a controller callback after its predecessor succeeds. A later ready operation can overtake an earlier operation waiting on a dependency, even on the same unit:

.. code-block:: cpp

   const miaow::TaskId initialized = job.add_task(unit, "initialize", heat_config);
   const miaow::TaskId updated = job.add_task(unit, initialized, "update");
   const miaow::TaskId queried =
       job.add_task(unit, updated, "get_current_time");
   job.add_task(unit, queried, "finalize");

These dependencies require successful predecessors. If an operation fails, its dependent finalizer also fails without dispatch. A controller can submit a separate finalization task after receiving the failure record to attempt cleanup.

The bundled subprocess worker retains one ``DynamicBmiTaskExecutor`` in each child process and supports the same operations and task payloads.

The exposed individual operations are ``initialize``, ``update``, ``update_until``, ``get_current_time``, ``get_value``, ``get_value_at_indices``, ``set_value``, and ``finalize``. Grid queries are unavailable. Indexed writes are available through BMI programs.

``update_until`` takes a target time as a ``double``. ``get_current_time`` returns the current time as a ``double`` in ``TaskResult::output_``. Both times are in the model's native time units.

The executor retains the model until finalization and can initialize a fresh model afterward. Dynamic models retain their loaded plugin for that lifetime. Updates, time queries, value access, and finalization require an initialized model. ``run`` and a second ``initialize`` are rejected while a model is retained. Clock tolerance applies only to complete runs.

A failed initialization releases the model. Exceptions during updates, queries, or value access, including argument and metadata errors, leave the retained model usable only for finalization. A finalization attempt releases the model even if it fails. Submit ``finalize`` explicitly to receive its result; executor destruction attempts cleanup but cannot report errors as task results.

The ``09_bmi_operations`` example initializes one heat model, queries its time, performs two updates with a query after each, and finalizes. The ``01_heat`` example performs a complete run.

Variable value access
^^^^^^^^^^^^^^^^^^^^^

``job.add_task(...)`` returns a ``TaskId`` when the task is added. When the BMI executor runs ``get_value``, it places the complete variable in ``TaskResult::output_`` as a flat ``caf::config_value::list``. Scalars use one-element lists. The elements follow the model's flattened ordering and retain its units. The ``set_value`` operation copies the supplied list into the variable and produces no output on success.

For ``get_value_at_indices``, pass a ``std::vector<int>`` of zero-based indices in the model's flattened ordering to ``job.add_task()``. The executor passes a pointer to the index data and the number of indices to the model's ``GetValueAtIndices()``. It places the selected elements in ``TaskResult::output_`` as a flat list in the supplied index order. For models loaded through the dynamic Fortran backend, the bundled C interoperability bridge returns BMI failure for indexed reads. Complete-variable reads remain available. Fortran models exposed through a C++ BMI wrapper use the C++ backend.

For either read operation, a controller that needs the list calls ``job.request_output(id)`` before dispatch. Once the task succeeds, its completion callback can read the list with ``job.output(id)``. For example, the following requests the three selected elements for the controller.

.. code-block:: cpp

   const miaow::TaskId selected = job.add_task(
       unit, updated, "get_value_at_indices", variable_name,
       std::vector<int>{3, 55, 107});
   job.request_output(selected);

BMI metadata selects a native ``float``, ``double``, or ``int`` buffer. Setters require CAF real elements for floating-point variables and CAF integer elements for integers. Reads represent floats exactly as doubles; writes to float variables apply normal rounding. Finite values outside the float range and integers outside the native int range are rejected. NaN and infinity are preserved.

Item sizes must match the native type, byte counts must be non-negative multiples of the item size, and whole-variable setter lists must match the element count. Unsupported types or inconsistent metadata fail the task. The Fortran bridge translates ``real``/``float`` to ``float``, ``integer``/``int`` to ``int``, and ``double``/``float64``/``double precision`` to ``double``.

BMI programs
------------

A ``miaow::BmiProgram`` holds an immutable list of typed instructions. A single task executes them in order on one initialized model. For example, the following program sets a temperature field from an upstream output, advances the model once, and reads runoff.

.. code-block:: cpp

   const miaow::BmiProgram program{
       miaow::BmiSetValue{"temperature", miaow::BmiInput{0}},
       miaow::BmiUpdate{},
       miaow::BmiGetValue{"runoff"}};
   const miaow::TaskId advanced = job.add_task(
       unit,                            // Retained model
       initialized,                     // Ordering prerequisite
       program,                         // Instructions to execute
       miaow::output_of(temperatures));  // Input 0

``BmiInput{0}`` selects the entire first input. ``BmiInput{0, offset, count}`` selects a contiguous slice starting at a zero-based offset. Omitting the count selects the remaining elements. A setter can also take a literal numeric vector. Both forms use the same native conversions as individual BMI tasks.

``BmiSetValueAtIndices{"temperature", std::vector<int>{4, 1, 3}, miaow::BmiInput{0}}`` writes the three values from input 0 to the selected elements and leaves other elements unchanged. Indices are zero-based. Supply a ``BmiInput`` instead of the index vector to select different elements on each call. The number of values must match the number of indices. The bundled dynamic Fortran bridge returns BMI failure for indexed writes.

``BmiGetValueAtIndices{"temperature", std::vector<int>{4, 1, 3}}`` reads elements in the specified order. Supply a ``BmiInput`` in place of the vector to read the indices from an input array. Each read appends its flat values to the output in instruction order. Setters and updates add no output. To repeat operations within one task, build a local ``std::vector<miaow::BmiInstruction>`` in a loop. A function returning ``miaow::BmiProgram`` can use ``return instructions;`` to move the vector into the program. Passing a named vector to ``cache_on_first_use()`` copies its instructions unless you pass ``std::move(instructions)``.

A failed instruction stops execution. Earlier model changes remain applied, and the model then permits only finalization. Initialization and finalization are separate tasks.

Caching a program
^^^^^^^^^^^^^^^^^

When the simulation unit and job actor share a process, they share the program’s immutable instructions directly. Otherwise, ``cache_on_first_use()`` allows the executor to retain the instructions after the first successful execution, with subsequent executions transmitting only the program ID and inputs. Calling the helper schedules no work. For example, to reuse the program above with successive temperature fields, replace the submission with the following loop.

.. code-block:: cpp

   const miaow::BmiProgram cached_program = miaow::cache_on_first_use(program);
   miaow::TaskId previous = initialized;
   for (miaow::TaskId forcing : temperature_tasks) {
       previous = job.add_task(
           unit,                        // Retained model
           previous,                    // Ordering prerequisite
           cached_program,              // Same program on every call
           miaow::output_of(forcing));  // Input 0 for this call
   }

Each execution reads its own inputs, updates the model, and produces a fresh output. Reuse the returned program or a copy. Independently constructed programs have distinct identities, even when their instructions are identical. Finalization clears the cache. A plain program sends its instructions with each request across a process boundary.

Dynamic BMI plugin
------------------

Register a backend and shared library once per plugin. Each unit creates its own model when it executes ``initialize`` or ``run``. Units that share a registration can use different initialization files.

.. code-block:: cpp

   miaow::TaskExecutorRegistry registry;
   const miaow::TaskExecutorId executor =
       registry.add<miaow::DynamicBmiTaskExecutor>(
           miaow::DynamicBmiBackend::fortran,  // Plugin interface
           plugin_path);                      // Shared library
   miaow::Runtime runtime(registry);
   miaow::Job job;
   const miaow::SimulationUnitId unit = job.add_unit("model", executor);
   job.add_task(unit, "run", init_config, tolerance_seconds);

   // Submit the job
   miaow::JobHandle job_handle = runtime.submit_job(std::move(job));

   // Wait for completion and retrieve the job record
   const miaow::JobRecord record = job_handle.get();

Subprocesses require a PMIx build and a launcher that supports dynamic jobs. For a dedicated child process per unit, replace the executor registration above with the following call. The bundled worker receives the backend and library path when it starts. Pass ``miaow::DynamicBmiBackend::cpp`` for a C++ plugin in either execution mode.

.. code-block:: cpp

   const miaow::TaskExecutorId executor = registry.add_bmi_subprocess(
       miaow::DynamicBmiBackend::fortran,  // Plugin interface
       plugin_path);                      // Shared library

A subprocess-backed unit keeps its child and dynamic executor alive between operations until removal or job completion. Individual operations retain an initialized model and its plugin; complete ``run`` tasks each create and finalize a fresh model.

Schedule ``finalize`` before normal unit removal or job completion to receive the model's cleanup result. On unit removal, job completion, task or job timeout, and Runtime destruction, subprocess shutdown requests orderly worker exit. After the active call returns, the bundled worker releases its executor, which attempts finalization if a model remains.

``RuntimeOptions::subprocess_shutdown_grace_period_`` allows 5 seconds by default for the active call, finalization, and process exit. On expiry, the process manager asks the launcher to terminate the child. Finalization is best effort and cannot run after forced termination or a process crash. Unexpected child termination also loses the retained model; MIAOW reports a unit failure rather than recreating its state.

Custom executables can implement the same :ref:`task contract <custom-subprocess-executables>`.

Dynamic C++ plugins must export the ``bmi_model_create()`` and ``bmi_model_destroy(...)`` symbols as C linkage. Dynamic Fortran plugins must export ``register_bmi(void**)`` for the linked `NOAA-OWP iso_c_fortran_bmi bridge <https://github.com/NOAA-OWP/iso_c_fortran_bmi>`_. See ``examples/03_dynamic_bmi`` for examples of concrete C++ and Fortran plugin workflows.

Model timekeeping
-----------------

``time_step_tolerance_seconds`` defines the absolute tolerance for the final-time comparison. When omitted, it uses ``miaow::default_bmi_time_step_tolerance_seconds`` (``1e-4`` seconds). An explicit value overrides the default. It must be finite, non-negative, and less than half the model time step. MIAOW converts the tolerance to the units reported by ``GetTimeUnits()``, supporting seconds, minutes, hours, and days with common abbreviations and singular or plural names.

The runner calls ``Update()`` repeatedly and fails the task if an update passes the end time beyond this tolerance. A model already at its end time receives initialization and finalization with no updates.

Diagnostics and artifacts
-------------------------

When ``RuntimeOptions::output_root_`` or CLI ``--output_root`` is set, MIAOW writes ``<output_root>/run_<run_id>/job_<job_id>.json``. It contains a job summary, controller output, failure messages, artifact references, and a compact task profile with unit and operation tables. A controller can collect numerical values during execution and return selected values through ``JobRecord::output_``. Failed subprocess logs are retained under ``<output_root>/run_<run_id>/logs/job_<job_id>/``. Model-output paths are controlled by the application or executor.

Scientific output files and their locations are controlled by the model's initialization configuration. BMI tasks produce no additional scientific output or resolved configuration files.
