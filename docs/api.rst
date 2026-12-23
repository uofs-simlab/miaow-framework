API reference
=============

Core runtime
------------

Identifiers and task status
~~~~~~~~~~~~~~~~~~~~~~~~~~~

.. doxygentypedef:: miaow::TaskExecutorId

.. doxygentypedef:: miaow::TaskId

.. doxygentypedef:: miaow::SimulationUnitId

.. doxygentypedef:: miaow::JobId

.. doxygentypedef:: miaow::WorkflowChildId

.. doxygenenum:: miaow::TaskStatus

.. doxygenfunction:: miaow::task_status_to_string

Task and job data
~~~~~~~~~~~~~~~~~

.. doxygenstruct:: miaow::TaskOutputReference
   :members:

.. doxygenfunction:: miaow::output_of

.. doxygenclass:: miaow::Job
   :members:

.. doxygenclass:: miaow::SimulationUnit
   :members:

.. doxygenstruct:: miaow::Task
   :members:

.. doxygenstruct:: miaow::TaskRecord
   :members:

.. doxygenstruct:: miaow::TaskResult
   :members:

.. doxygenstruct:: miaow::UnitFailure
   :members:

.. doxygenstruct:: miaow::TaskTiming
   :members:

.. doxygenstruct:: miaow::JobRecord
   :members:

.. doxygentypedef:: miaow::JobHandle

Runtime orchestration
~~~~~~~~~~~~~~~~~~~~~

.. doxygenclass:: miaow::TaskExecutor
   :members:

.. doxygenenum:: miaow::TaskGenerationPolicy

.. doxygenclass:: miaow::JobController
   :members:

.. doxygenclass:: miaow::SingleTaskPerUnitController
   :members:

.. doxygenclass:: miaow::TaskExecutorRegistry
   :members:

.. doxygenfunction:: miaow::run_subprocess_worker

.. doxygenstruct:: miaow::RuntimeOptions
   :members:

.. doxygenclass:: miaow::Runtime
   :members:

Workflow orchestration
~~~~~~~~~~~~~~~~~~~~~~

Use ``Runtime::submit_job()`` to run a standalone job. ``Runtime::submit_workflow()`` adds an optional controller layer that can submit jobs or nested workflows and receive their results.

.. doxygenclass:: miaow::Workflow
   :members:

.. doxygenclass:: miaow::WorkflowController
   :members:

.. doxygenstruct:: miaow::WorkflowRecord
   :members:

.. doxygentypedef:: miaow::JobResult

.. doxygentypedef:: miaow::WorkflowResult

.. doxygentypedef:: miaow::WorkflowHandle

BMI integration
---------------

BMI configuration
~~~~~~~~~~~~~~~~~

Pass BMI configuration as a ``caf::config_value::dictionary`` argument to ``Job::add_task()`` or the ``Task`` constructor. See :doc:`bmi` for dictionary fields and examples.

.. doxygenenum:: miaow::DynamicBmiBackend

.. doxygenvariable:: miaow::default_bmi_time_step_tolerance_seconds

BMI programs
~~~~~~~~~~~~

.. doxygenclass:: miaow::BmiProgram
   :members:

.. doxygenfunction:: miaow::cache_on_first_use

.. doxygentypedef:: miaow::BmiInstruction

.. doxygenstruct:: miaow::BmiInput
   :members:

.. doxygenstruct:: miaow::BmiSetValue
   :members:

.. doxygenstruct:: miaow::BmiSetValueAtIndices
   :members:

.. doxygenstruct:: miaow::BmiUpdate

.. doxygenstruct:: miaow::BmiGetValue
   :members:

.. doxygenstruct:: miaow::BmiGetValueAtIndices
   :members:

Task executors
~~~~~~~~~~~~~~

.. doxygenclass:: miaow::BmiTaskExecutor
   :members:

.. doxygenclass:: miaow::StaticBmiTaskExecutor
   :members:

.. doxygenclass:: miaow::DynamicBmiTaskExecutor
   :members:

.. doxygenfunction:: miaow::bmi_subprocess_executable_path

I/O and CLI helpers
-------------------

.. doxygenfunction:: miaow::to_json

.. doxygenfunction:: miaow::print_job_summary

.. doxygenfunction:: miaow::all_tasks_succeeded

.. doxygenfunction:: miaow::ensure_expected_run_dir

.. doxygenfunction:: miaow::parse_runtime_cli_options
