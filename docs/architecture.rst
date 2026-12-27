Architecture
============

MIAOW's actor hierarchy draws on the design that `Klenk and Spiteri (2024) <https://doi.org/10.1007/s10586-024-04318-5>`_ developed for `SUMMA-Actors <https://github.com/uofs-simlab/Summa-Actors>`_.

Orchestration model
-------------------

A ``Job`` groups simulation units, tasks to execute on them, and a controller that can add work in response to results. An application can submit a job directly with ``Runtime::submit()``.

Workflows are optional layers of coordination above jobs. A ``Workflow`` can submit jobs and use their results to decide what to run next. It can also submit other workflows, allowing multiple levels of coordination within the same runtime.

A ``SimulationUnit`` is the basic unit of computation orchestrated by MIAOW, such as a whole model or a spatial subdomain. A ``Task`` requests an operation on a particular unit and supplies its arguments. Each unit owns an executor: a C++ object implementing the ``TaskExecutor`` interface that carries out those operations. The executor can retain state between tasks.

The coordinator's orchestrator spawns each workflow and job actor and routes each child outcome to the workflow that submitted it. Each workflow actor runs its ``WorkflowController``. Each job actor runs its ``JobController`` and dispatches tasks to its simulation-unit actors.

A simulation-unit actor owns its executor and saved outputs wherever it runs. For an isolated unit, the selected rank launches a child process to host the actor. The diagram shows an in-process unit on rank zero and an isolated unit in a subprocess launched by rank one. The job actor on rank zero sends tasks directly to both units. Solid arrows show actor creation, process launches, and object ownership. Dotted arrows show submissions and requests between actors.

.. mermaid:: diagrams/orchestration.mmd
   :alt: Rank zero runs a simulation unit and delegates creation of an isolated unit to rank one
   :align: center

.. _distributed-runtime:

Distributed runtime
-------------------

With ``MIAOW_USE_PMIX=ON``, MIAOW detects a PMIx launch through ``PMIX_NAMESPACE``. Each process constructs one ``Runtime`` with its own CAF actor system. Register the same executors in the same order on each process. Only rank zero creates the run directory, submits work, and writes job records.

.. code-block:: cpp

   miaow::Runtime runtime(registry, options);
   if (!runtime.is_coordinator()) {
       return runtime.wait_for_shutdown();
   }

   miaow::JobHandle handle = runtime.submit(job);
   miaow::JobRecord record = handle.get();

``rank()`` returns the process's PMIx rank. ``process_count()`` includes the coordinator. A direct launch without PMIx runs locally with rank zero and a process count of one.

In a multi-process run, rank zero shares its CAF registration port through PMIx. On each other rank, ``Runtime`` connects to the coordinator and asks its local ``process_manager_actor`` to register. The local manager sends its rank, hostname, and peer port to the coordinator's manager, which obtains the sender's CAF handle through ``current_sender()``. The local runtime waits for acknowledgement. The coordinator prints the rank and hostname table once every process has registered. Registration has a 60-second deadline after endpoint exchange. Use a trusted network that allows TCP connections between the participating processes. CAF messages are unencrypted.

Job and workflow actors run on rank zero. While the main thread on each other rank waits in ``wait_for_shutdown()``, its CAF scheduler runs simulation units. Once all jobs and workflows have stopped, the coordinator's process manager asks the other managers to stop and waits for their CAF termination notifications. Each process releases its CAF actor system before finalizing PMIx.

Simulation unit placement
^^^^^^^^^^^^^^^^^^^^^^^^^

Pass a rank to ``Job::add_unit()`` to select a process. For example, in a two-process run, the following units execute on different ranks:

.. code-block:: cpp

   const miaow::UnitHandle source = job.add_unit("source", executor_id, 0);
   const miaow::UnitHandle receiver = job.add_unit("receiver", executor_id, 1);

Omit the rank for automatic placement. Jobs share one round-robin sequence starting at rank zero. The process manager on rank zero assigns the next rank when a job first requests a unit. Explicit assignments leave the next automatic rank unchanged. A rank outside the launch fails the job when the unit first needs an actor.

The job actor schedules tasks and tracks dependencies. The process manager on rank zero assigns ranks, records each unit's placement, and arranges connections between producers and consumers. The selected process manager uses its local executor registry to start the unit on that rank or in a subprocess. In both cases, all tasks for the unit use the same simulation-unit actor.

Consumers request outputs from producer actors. CAF routes messages to an isolated unit through the rank that launched its child process. In a single-process run, tasks skip the connection check. In a multi-process run, the job asks the coordinator's manager to check connections before dispatching a task that references outputs from other units. The manager remembers which peers it has introduced for that job. Each rank already has a connection to rank zero. For a transfer between two other ranks, the job waits for a direct connection before dispatching the consumer. The lower rank initiates the connection to the higher rank, regardless of which unit produces the output. CAF reuses that connection for subsequent transfers. Two nonzero ranks that never exchange outputs need no direct connection.

Rank zero schedules tasks and receives completion records. If the application calls ``TaskHandle::request_output()``, the producer also sends that output to rank zero.

Make model libraries and input paths available on each process that uses them. For file outputs, the target directory must be accessible from the process writing the files. MIAOW does not copy files between nodes.

Workflow execution
------------------

Submit a controller with ``Runtime::submit()`` and use the returned ``WorkflowHandle`` to retrieve a ``WorkflowRecord`` or observe an exception. The record contains the controller's final ``caf::config_value`` in ``output_`` and elapsed seconds in ``run_time_``. The controller submits child jobs or workflows, processes their results, and can submit further children in response.

Workflow timing uses ``std::chrono::steady_clock`` from workflow actor startup through controller finalization, including child execution, resource waits, and callbacks. It excludes delivery of the final record to the submitter.

The workflow actor calls these controller methods serially.

- ``initialize(Workflow&)`` submits the initial children using ``submit()``. Each call returns a ``WorkflowChildId`` immediately, identifying a direct child job or workflow within that parent workflow. Both kinds of child share the parent's ID sequence, which is independent of the runtime-wide ``JobId`` assigned to each job. The controller can use the ID to associate each completion with its submitted child.
- ``callback(Workflow&, WorkflowChildId, const JobResult&)`` receives a completed job. The overload taking ``const WorkflowResult&`` receives a completed workflow. The controller can submit more children from either callback. Result references are borrowed for the duration of the callback.
- ``finalize()`` returns the workflow's structured output once all children have finished and the last call to ``initialize()`` or ``callback()`` has returned. A workflow with no children finalizes after initialization. The default returns a null ``caf::config_value``.

``JobResult`` holds either a ``JobRecord`` or an ``std::exception_ptr``. A job record can contain failed tasks. Call ``all_tasks_succeeded(record)`` when the next step depends on every task succeeding. ``WorkflowResult`` holds either the child's ``WorkflowRecord`` or an ``std::exception_ptr``. The default callbacks propagate exceptions. Override a callback to handle a failed child and decide what to run next. If a controller method throws, the workflow drains its accepted children before reporting a ``std::runtime_error`` with the failure message. Failed workflows and runtime shutdown produce no final workflow record.

Register the task executors before constructing ``Runtime`` and pass their IDs to job builders used in ``initialize()`` or ``callback()``. Jobs at every workflow depth share that runtime's task slots. Workflow actors wait for completion messages, leaving slots available to their children. Application code can wait on ``WorkflowHandle::get()`` outside the actor system. Keep controller methods short so the workflow actor can handle further replies and shutdown messages.

Job execution
-------------

A caller declares units, assigns tasks to them, and submits the job through ``Runtime`` or its parent ``Workflow``. The job actor then schedules those tasks and records their completion.

Simulation units
^^^^^^^^^^^^^^^^

``job.add_unit(feature_id, executor_id)`` returns a ``UnitHandle``. The feature ID labels the scientific unit and the executor ID selects its registered executor. Each unit has a zero-based ID that the job never reuses.

``runtime.submit(job)`` and ``workflow.submit(job)`` take ownership of the job, even when called with a named variable. Submitting a workflow transfers ownership of its controller in the same way. A submitted job cannot be submitted again.

Unit and task handles can be copied into a controller before submission. They remain valid across job moves and do not keep the job alive. Once submitted, only the job's own controller can change its tasks, during ``initialize()`` or ``callback()``. Calling a handle's mutation methods outside those calls after submission or after the job expires throws ``std::logic_error``.

Unit labels must be nonempty, contain no path separators, and be unique among units accepting work. ``add_unit()`` checks these rules before admitting the unit.

For example, with an executor registered as ``executor`` that accepts an operation named ``increment`` and an integer argument, we can create a job with two units and submit tasks to them as follows:

.. code-block:: cpp

   miaow::Job job;
   const miaow::UnitHandle a = job.add_unit("A", executor);
   const miaow::UnitHandle b = job.add_unit("B", executor);
   job.add_task(a, "increment", 2);
   job.add_task(b, "increment", 1);
   job.add_task(a, "increment", 3);
   miaow::JobHandle result = runtime.submit(job);

.. _task-execution:

Task dispatch and executors
^^^^^^^^^^^^^^^^^^^^^^^^^^^

The job scans queued tasks in submission order and selects the first whose prerequisites have succeeded and whose target unit is idle. A ready task can overtake an earlier blocked task, including on the same unit. Submission order gives ready tasks priority. Use task dependencies to require a particular order. ``Job::max_workers()`` limits concurrent tasks in that job, independently of unit count. An idle unit does not reserve a thread.

A job's worker limit is set using ``Job::set_max_workers()``. A job with no explicit limit inherits ``RuntimeOptions::max_workers()`` at submission, which defaults to one. The runtime option ``RuntimeOptions::set_max_total_workers()`` is used to cap occupied task slots across all jobs in a runtime. Each job with a ready task and an idle simulation unit requests one slot at a time. The orchestrator grants slots in request order, so jobs with ready work can use capacity left idle by other jobs, up to their per-job limits. For example, with a shared limit of eight and both job limits set to eight, either job can use all eight slots while the other is idle. If this is not set, there is no global cap, and we instead rely solely on per-job limits. The job reserves a worker slot before requesting a unit actor and records the dispatch offset when it sends the task. The slot remains occupied while the unit fetches inputs, executes the task, and returns the result. A consumer waiting for a producer can therefore keep another ready task from dispatching. If the unit fails during the task, the job releases its slot after the actor terminates and the process manager receives confirmation of any child process exit. Idle executors and model instances can remain resident without occupying a slot.

The parent CAF scheduler defaults to work stealing; see `CAF's configuration documentation <https://actor-framework.readthedocs.io/en/1.1.0/core/ConfiguringActorApplications.html#configuration-files>`_. CAF 1.1.0 selects one scheduler thread per detected logical CPU, with a minimum of four threads. On Linux, an available cgroup CPU quota replaces the detected CPU count and is rounded up, still with a minimum of four threads. Set ``RuntimeOptions::caf_scheduler_policy_`` or ``RuntimeOptions::caf_scheduler_threads_`` to override either choice. These settings govern how parent actors share threads. The worker limits govern how many task requests the job or runtime can have in flight.

On first dispatch, the job asks the selected rank's process manager to create the unit. The unit constructs one ``TaskExecutor`` before executing that task and reuses the executor for subsequent tasks. Declaring a unit does not create its actor or initialize a BMI model. BMI initialization occurs when the executor handles an ``initialize`` or ``run`` task. The job allows at most one active task per unit, and operations on that unit execute serially.

A unit's ``TaskExecutorId`` selects an executor registered through ``TaskExecutorRegistry``. The registration determines where its task code runs:

.. list-table::
   :header-rows: 1
   :widths: 40 35 25

   * - Registration
     - Task executor
     - Actor and executor run in
   * - ``add<MyTaskExecutor>(...)``
     - ``MyTaskExecutor``
     - Selected rank
   * - ``add_subprocess(executable)``
     - Executor registered by the child
     - Child process
   * - ``add_bmi_subprocess(backend, plugin_path)``
     - ``DynamicBmiTaskExecutor``
     - Child process

The child selects an executor from its own registry when it calls ``run_subprocess_worker()``. See :ref:`subprocess-execution`.

Task dependencies and output references
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Declaring prerequisites
~~~~~~~~~~~~~~~~~~~~~~~

``Job::add_task()`` returns a ``TaskHandle``. Controller callbacks receive handles for completed tasks. Use ``task.id()`` for the zero-based index in the job record and ``task.unit()`` for the target unit. A ``JobId`` identifies a submitted job within its runtime.

- Add tasks before submission or from ``JobController::initialize()`` or ``JobController::callback()``. Each task's arguments and dependencies are fixed when it is added.
- Add each prerequisite first. ``Job::add_task()`` throws ``std::invalid_argument`` if a prerequisite ID does not name an earlier task. This ordering prevents cycles.
- Use handles from the same job. Passing a handle from a different job throws ``std::invalid_argument``, even when both jobs assigned the same numeric ID.

For explicit prerequisites, pass a task handle or a vector of task handles before the operation name. A ``producer.output()`` argument also makes its producer a prerequisite.

.. code-block:: cpp

   // No dependencies
   const miaow::TaskHandle source_update = job.add_task(source, "update");

   // One dependency: the source update
   const miaow::TaskHandle source_get_value =
       job.add_task(source, source_update, "get_value", source_variable);

   // Wait for the preceding receiver task and the producer of the input value
   job.add_task(receiver, previous_receiver_task,
                "set_value", receiver_variable, source_get_value.output());

Dispatch and prerequisite failures
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

A task can dispatch once all its prerequisites have succeeded and its unit is available. Each unit executes one task at a time. If an earlier ``update`` is waiting on another unit, a later ``get_current_time`` on the same model can run first. To query the time after that update, pass the update's task handle as a prerequisite.

If a prerequisite fails, its dependents fail before dispatch. The failure propagates to tasks that depend on them. The controller receives the completed task handles under its callback policy and can submit recovery or finalization tasks without the failed prerequisite. A finalizer that fails before dispatch has never called the model's cleanup code.

.. mermaid:: diagrams/task_dependencies.mmd
   :name: task-dispatch-diagram
   :alt: Job actor event handling, dependency checks, task dispatch, and completion
   :align: center

Passing another task's output as an argument
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

``producer.output()`` returns a ``TaskOutputReference`` for the producer's complete ``TaskResult::output_``. The task constructor records the argument position and producer ID in ``Task::output_references_``. ``Job::add_task()`` adds the producer to the task's prerequisites and rejects producer IDs that do not name earlier tasks or references with invalid argument positions.

For example, ``job.add_task(unit, "sum", producer.output(), 3)`` waits for ``producer`` to succeed. If the producer returns ``42``, the executor receives ``42`` and the literal ``3`` as the two arguments to ``"sum"``.

#. Before reporting completion, the producing ``SimulationUnit`` stores ``TaskResult::output_`` in ``task_outputs_`` under the producer task ID. Later tasks on that unit store their outputs under their own IDs.
#. For each entry in ``Task::output_references_``, ``Job::send_task()`` sends the consuming unit the index in ``Task::args_`` to fill, the producer task ID, and the producing unit's ``caf::actor`` handle.
#. ``SimulationUnit::fetch_inputs()`` reads from its own ``task_outputs_`` when both tasks belong to the same unit. For another unit's output, it sends ``core::fetch_output_atom_v`` and the producer task ID to that unit, which replies directly with the value.
#. Once all inputs are ready, ``fetch_inputs()`` requests authorization from the job actor. The job actor starts the task timeout and delegates execution back to the simulation unit.

Releasing task data and removing simulation units
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Use the running ``Job&`` supplied to the controller. Unit removal can be requested in ``initialize()`` or ``callback()``. Release task data in ``callback()`` once the task has a completion record. Calling either method before submission throws ``std::logic_error``.

- ``job.release_task_data(producer)`` releases one completed task's data and rejects new references to its output. Queued consumers that need the output fail before dispatch. Once the job removes a consumer from the queue and reserves its worker slot, that consumer retains access even while the process manager creates its unit or connects two ranks. The producer keeps the output until the last such consumer finishes or fails.
- ``job.remove_unit(unit)`` closes the unit to new tasks and new references to its outputs. Consumers accepted before removal can still fetch those outputs, including consumers still queued when removal is requested. The job shuts the unit down after its own accepted tasks and all accepted consumers of its outputs have finished or failed.

When the simulation unit and job actor share a process, they share immutable BMI instructions directly. For a unit on another rank or in a subprocess, the job tracks programs marked with ``cache_on_first_use()`` separately for each unit. On first dispatch, ``Job::UnitBinding`` assigns an ID and the job sends it with the instructions and current inputs. The unit's ``BmiTaskExecutor`` retains the program after successful execution.

The job confirms the ID when the unit reports success. Later dispatches to that unit send only the ID and current inputs. A failed first attempt leaves the instructions in the next request. Each unit handles one request at a time, so caching needs no registration task or additional dependency. Releasing task data leaves the program available. Finalization clears both mappings, and the job drops its mapping when the unit terminates.

When the final consumer is known, schedule release while building the job. The job checks for completed producers and consumers after controller callbacks and at job completion.

.. code-block:: cpp

   const miaow::TaskHandle forcing = job.add_task(reader, "read");
   const miaow::TaskHandle runoff = job.add_task(model, "simulate", forcing.output());
   forcing.release_after(runoff);

Use ``producer.release_after({first, second})`` to wait for both consumers. Use ``initialization.release_on_completion()`` for a task whose output no later task needs. These calls leave ordering dependencies intact. The job cannot infer whether a future callback will add another consumer.

A controller can also release the producer's data directly in the final consumer's completion callback.

.. code-block:: cpp

   if (completed_task == final_consumer) {
       job.release_task_data(producer);
   }

For the producer task, ``release_task_data()`` clears ``Task::args_``, ``Task::dependencies_``, and ``Task::output_references_``. It also erases the job's collected output, if present, and resets ``Task::program_``. The instructions remain in memory until the last owner releases its reference. Finish reading borrowed task data before releasing it. Repeated release is harmless.

The task ID continues to index the same entries. The following fields remain allocated:

- ``Task::unit_id_``, ``Task::operation_``, and ``Task::task_output_dir_`` identify the operation and its output directory.
- ``TaskRecord::status_``, ``TaskRecord::message_``, and ``TaskRecord::artifact_paths_`` retain the completion record. Dependencies that require only successful completion remain valid.
- ``TaskTiming`` retains the dispatch, execution, and completion offsets.

Job lifecycle
^^^^^^^^^^^^^

After submission, the job actor calls ``initialize()``, prepares accepted tasks, and dispatches ready work. It stores each completion as a ``TaskRecord`` by task ID and delivers completed task handles under the controller's callback policy.

The sequence below shows one job with one unit in a single-process runtime. Open arrowheads are asynchronous CAF messages; dashed arrows are replies or termination notifications; filled arrowheads are local calls, actor creation, or labelled OS signals:

.. mermaid:: diagrams/job_execution.mmd
   :alt: Job submission, lazy unit creation, repeated tasks, and completion
   :align: center

When no tasks are queued or running and the controller adds no more tasks, the job actor asks the process manager to stop each unit. It waits for all units to terminate. It then calls ``JobController::finalize()``. The orchestrator delivers the ``JobRecord`` through the caller's ``JobHandle`` future or to the parent workflow's callback.

Job controllers
---------------

Controller methods
^^^^^^^^^^^^^^^^^^

The job actor calls the controller methods serially.

- ``initialize(Job&)`` runs once before initial dispatch, and may declare units and add tasks alongside caller-provided work. If the job has no tasks after initialization, it calls ``finalize()`` and returns empty result and timing vectors.

- ``callback(Job&, completed_tasks, failed_units)`` receives new completed task handles and unit failures. The controller may append tasks or declare, remove, or replace units. The job waits for the callback to return before dispatching any tasks it added.

- ``finalize()`` runs once when creating the final job record, after units have shut down. It returns structured job output and also runs for empty jobs and job timeouts.

Blocking a controller method delays dispatch, result handling, and job timeouts.

Calling ``Job::fail(reason)`` or throwing from a controller method causes ``JobHandle::get()`` to throw instead of returning a ``JobRecord``. Runtime shutdown also produces no final job record.

Callback policies
^^^^^^^^^^^^^^^^^

Each ``JobController`` selects a ``TaskGenerationPolicy`` through its constructor:

- ``asynchronous`` (default): call ``callback()`` after a task succeeds or fails, or a unit fails.
- ``batch_synchronous``: call ``callback()`` after every task in the current batch has a success or failure result and no task from that batch is still running. Caller-provided tasks and tasks added during initialization form the first batch; tasks added by each callback form the next batch.

Both policies deliver each completed task handle once, in completion order, through ``std::span<const TaskHandle> completed_tasks``. Unit loss can deliver several handles in one callback. The span is borrowed for the call.

Lookups work as soon as tasks and units are added. Task additions can invalidate definition and result references; unit additions can invalidate label references. Whole-job timeouts finalize unfinished results without invoking another callback.

.. _subprocess-execution:

Subprocess execution
--------------------

Subprocess execution gives each unit a separate address space. Models that use process-global state can therefore run concurrently without sharing that state. MIAOW can also stop a timed-out task by terminating its child process.

Subprocess execution requires ``MIAOW_USE_PMIX=ON`` and a launcher that supports dynamic jobs, termination, and exit notifications. Use ``prterun -n 1`` for one process that launches isolated units locally.

On first dispatch of a unit registered with ``TaskExecutorRegistry::add_subprocess()`` or ``add_bmi_subprocess()``, the selected rank's ``process_manager_actor`` requests one child on its own node through ``PMIx_Spawn_nb``. The child has its own ``Runtime``, CAF actor system, and process manager. Its manager creates one ``SimulationUnit`` using the child's executor registry. Each child occupies a launcher slot in a separate PMIx namespace and has no shared process rank.

By default, each child's CAF actor system uses one scheduler thread with the ``sharing`` policy, which sleeps while idle. To override those settings for the children created from a registration, use ``add_subprocess(executable, "stealing", 2)`` or supply another supported policy and positive thread count. The child's executor still executes its tasks serially.

Each child writes stdout and stderr to ``unit_<unit_id>_stdout.log`` and ``unit_<unit_id>_stderr.log``, using the job's unit ID. The same files capture output across all tasks executed by that child.

The job sends tasks to the simulation-unit actor in the child. Consumers use that same handle to request earlier outputs. A synchronous executor can delay these requests until the call returns.

Registration and reuse
^^^^^^^^^^^^^^^^^^^^^^

The launching manager passes its loopback port and a unique launch ID to the subprocess. The subprocess's manager registers with the launching manager using the launch ID and executor ID. The launching manager obtains the sender's CAF handle through ``current_sender()`` and requests a simulation unit from that actor. The coordinator's manager reports automatic rank assignments to the job before launch. Once the executor is ready, the launching manager returns the unit's CAF handle to the job. The job reuses the handle for subsequent tasks and identifies the unit by its job and unit IDs when requesting shutdown, even during startup.

``RuntimeOptions::subprocess_startup_timeout_`` defaults to 5 seconds. The deadline starts when ``PMIx_Spawn_nb`` accepts the request and covers process launch, registration, and executor construction. If the deadline expires, the launching manager requests termination and waits for PMIx to report the child's exit before releasing the worker slot.

.. mermaid:: diagrams/subprocess_registration.mmd
   :alt: Subprocess launch, simulation-unit registration, and first task response
   :align: center

.. _custom-subprocess-executables:

Custom subprocess executables
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

An executable supplies the computation that runs in the child. MIAOW provides a BMI worker (see :doc:`bmi`); a custom executable can handle other operations. In the parent program, register its path, declare a unit, and append a task:

.. code-block:: cpp

   miaow::TaskExecutorRegistry registry;
   const miaow::TaskExecutorId custom_executor_id =
       registry.add_subprocess("/path/to/my_worker");

   miaow::Job job;
   const miaow::UnitHandle unit = job.add_unit("custom", custom_executor_id);
   job.add_task(unit, "run", "input");

The child executable links against MIAOW and registers an in-process executor. Pass the registry and the executor ID to ``run_subprocess_worker()``.

.. code-block:: cpp

   #include <miaow.hpp>

   class MyTaskExecutor final : public miaow::TaskExecutor {
     public:
       caf::result<miaow::TaskResult> execute(const miaow::Task&) override {
           return miaow::TaskResult{miaow::TaskStatus::succeeded, "custom task completed"};
       }
   };

   int main(int argc, char* argv[]) {
       miaow::TaskExecutorRegistry registry;
       const miaow::TaskExecutorId executor = registry.add<MyTaskExecutor>();
       return miaow::run_subprocess_worker(argc, argv, registry, executor);
   }


Cleanup
^^^^^^^

Successful results go directly to the job. For a failed operation, the subprocess manager forwards the result to the launching manager, which retains the logs and adds diagnostic information before replying to the job. An executor can return ``caf::sec::request_receiver_down`` because another actor stopped. This fails the operation and leaves the executor available for later tasks.

If child startup fails, the child terminates unexpectedly, or a task times out, the unit stops and reports ``UnitFailure``. Unit removal and job completion also stop the child.

The manager requests orderly shutdown so the active call can finish and the unit can release its executor before the child exits. ``RuntimeOptions::subprocess_shutdown_grace_period_`` defaults to 5 seconds and covers the active call, resource cleanup, and process exit. Set it to a non-positive duration for immediate forced termination. Until the unit handle arrives, the manager can only request forced termination.

If the grace period expires, the manager requests termination through ``PMIx_Job_control_nb`` with ``PMIX_JOB_CTRL_KILL``. Repeated shutdown requests do not extend the deadline. The job waits for ``PMIX_EVENT_JOB_END`` before releasing the task slot or reporting unit failure. If the launcher rejects termination and the subprocess never exits, shutdown waits indefinitely.

.. mermaid:: diagrams/subprocess_cleanup.mmd
   :alt: Orderly child shutdown, forced termination after a grace period, and PMIx exit notification
   :align: center

Failures and shutdown
---------------------

Task and unit failures
^^^^^^^^^^^^^^^^^^^^^^

An operation failure produces a failed ``TaskResult``; the unit remains available for later tasks. A ``UnitFailure`` means that the unit can no longer execute tasks. Failure to construct an executor, unexpected actor termination, and task timeout can cause a unit failure. For an isolated unit, failure to start the child or unexpected child termination also causes a unit failure.

``UnitFailure`` includes the unit handle ``unit_`` and a message describing the cause. Its running and queued tasks each receive one failed record. An idle unit can fail without producing a task record.

The callback receives the affected records and the ``UnitFailure`` together. Asynchronous policy reports the failure without waiting for other tasks; batch policy waits until no tasks from the batch remain queued or running. The default controller fails the job. A custom controller may continue other units, remove the failed unit, or construct a replacement. MIAOW does not recreate failed units or retry their tasks automatically. Replacement BMI units start without an initialized model.

Timeouts
^^^^^^^^

The job deadline covers input retrieval, including a wait for a producer to finish a synchronous operation before it can serve an earlier output. After resolving the inputs, the unit asks the job to authorize execution. The job starts the task timer before replying, so a synchronous executor cannot occupy the only scheduler thread before the timer starts. The timeout includes delivery and scheduling of the execution request. The unit signals completion before storing the output or collecting subprocess diagnostics. The job cancels the timer when it receives that signal.

A task timeout makes its unit unavailable and is reported to the controller as a ``UnitFailure``. At a job timeout, the job actor marks all unfinished tasks as failed and requests shutdown of all units. The controller cannot extend this deadline. Task records created because of the job timeout are not passed to ``callback()``; ``finalize()`` can return output based on earlier callbacks.

For an isolated unit, a task timeout starts child shutdown and waits for PMIx to report process exit before reporting ``UnitFailure``. Finishing during the shutdown grace period does not change the task's failure. Job results can arrive after their configured deadline while subprocess cleanup completes. Tasks executing in the parent process cannot be interrupted by a task or job timeout. Their actors stop after ``execute()`` returns, so their cleanup has no enforced time limit.

Runtime shutdown
^^^^^^^^^^^^^^^^

At the start of destruction, ``Runtime`` takes all remaining application promises for root jobs and workflows from its pending maps under a shared mutex. It releases the mutex, then settles those promises with ``std::runtime_error("Runtime shutdown")``. This includes submissions still queued before their actors exist. Completion uses the same mutex to take a promise, so completion and shutdown cannot both fulfill it. A late completion finds no pending promise and is ignored. Nested children return outcomes through CAF response promises.

The runtime then requests actor shutdown. The orchestrator sends a shutdown message to each active workflow and job actor and exits. A workflow actor exits when it handles shutdown. Each job actor requests shutdown of its units and waits for their cleanup, including child exit notifications, before exiting. After jobs and workflows stop, the coordinator asks its process manager to close. That manager waits for its peers to terminate before it exits.

All calls to runtime member functions must finish before destruction begins. The promise mutex does not make concurrent member calls during destruction safe.

Termination arrows to the CAF actor system below represent lifecycle events. The system waits for all actors to terminate before its destruction completes.

.. mermaid:: diagrams/runtime_shutdown.mmd
   :alt: Concurrent orchestrator shutdown and job cleanup
   :align: center

Results and records
-------------------

.. _indexed-task-results:

Indexed task records
^^^^^^^^^^^^^^^^^^^^

``Job::record(task)`` returns a ``const std::optional<TaskRecord>&``. The optional is empty until the job records the task's success or failure. It then holds the task's status, message, and artifact paths. The first recorded completion is final, even if a later reply arrives. The final ``JobRecord::task_records_`` contains a ``TaskRecord`` for every accepted task, in task-ID order. To read a requested output value during execution, use ``Job::output(task)``.

``Job::task(task)`` returns the task definition by reference. ``Job::timing(task)`` returns its timing offsets by value. An expired or foreign handle causes these lookups to throw ``std::invalid_argument``. Adding tasks can invalidate references borrowed from ``Job::task()`` or ``Job::record()``.

``task.unit()`` identifies the target, including when the task never dispatches. ``Job::unit_label(unit)`` returns its label after removal. Replacements may reuse a label but receive a new unit ID. Removal immediately closes the unit to new tasks and new references to its outputs. It destroys the executor and its snapshots after the unit's accepted tasks and their accepted output consumers finish or fail.

``Task::task_output_dir_`` is an optional application-supplied artifact directory. ``Job::add_task()`` resolves a relative directory against the caller's working directory. The executor receives this absolute path even if its process starts in a different directory. The path must be accessible from the execution node. Executors control model-output paths and create any directories they need. Artifact paths returned in ``TaskRecord::artifact_paths_`` are recorded without modification.

MIAOW passes file paths in task arguments and outputs without modification and does not require processes to share a working directory. Applications using MIAOW should use absolute paths for files shared between processes, for example by using `std::filesystem::absolute() <https://en.cppreference.com/cpp/filesystem/absolute>`_, and should ensure that those files are accessible from the nodes that use them.

Task timing
^^^^^^^^^^^

``TaskTiming`` stores dispatch, execution start, execution end, and first terminal-result offsets from job start in signed 64-bit nanoseconds, using ``std::chrono::steady_clock``. Timing collection is always enabled. ``Job::timing(task)`` returns a ``TaskTiming`` value; ``JobRecord::task_timings_`` indexes timings by task ID. An offset of ``-1`` denotes an event that has not occurred. Nanoseconds specify storage units, not measurement accuracy.

Subtract dispatch from completion only when both offsets are available. This duration includes scheduling, communication, and any cleanup before the result is recorded. Subprocess registration precedes the dispatch offset. A task that fails before dispatch has a completion offset but no duration. A timeout can be recorded before an in-process worker finishes cleanup; that worker continues to occupy capacity until termination.

For a synchronous in-process executor that returns a ``TaskResult``, ``execution_start_offset_ns`` and ``execution_end_offset_ns`` bracket the call to ``TaskExecutor::execute()``. The difference measures elapsed time, including any pauses during the call. The time before entry includes scheduling and input retrieval. The time after return includes output handling and delivery of the result. Execution offsets are unavailable for deferred replies, calls in another process, or tasks recorded without an immediate executor result.

The profile exports offsets as integer nanoseconds, with JSON ``null`` for unavailable events. Overall job runtime is reported in seconds and includes initialization, execution, unit cleanup, and controller finalization. Its measurement ends before file export.

Structured output
^^^^^^^^^^^^^^^^^

An executor returns a ``TaskResult`` containing its completion record and structured output. A controller that needs the value calls ``task.request_output()`` before dispatch. The completion callback can then read ``job.output(task)``. An unfinished, unrequested, released, or explicitly null output reads as null. To expose a value after the job ends, the controller returns it from ``finalize()``.

``JobController::finalize()`` supplies ``JobRecord::output_``, which is null by default.

When ``RuntimeOptions::output_root_`` is configured, the coordinator claims an unused ``run_<run_id>`` directory. Each job writes ``job_<job_id>.json`` directly in that directory during finalization. ``Runtime::run_directory()`` returns the absolute path on the coordinator and an empty string on other ranks or when file output is disabled. Timing collection remains enabled in either case. A write failure propagates through ``JobHandle::get()``. Finite double values retain enough digits to round-trip; non-finite numerical values are written as JSON ``null``.

Subprocess stdout and stderr files use ``logs/job_<job_id>/unit_<unit_id>_stdout.log`` and ``unit_<unit_id>_stderr.log`` within the run directory. Log directories are created only when a subprocess launches. When a subprocess reports a failed operation or exits unexpectedly, MIAOW retains the logs and includes their paths in the error message. MIAOW also retains the logs if shutdown interrupts a task, PMIx reports a nonzero exit status, or MIAOW requests forced termination. Otherwise, MIAOW removes the logs at shutdown. Empty job log directories are removed after all their units terminate, and the empty ``logs`` root is removed at runtime shutdown. Without an output root, diagnostics use temporary directories instead.

The record contains the job ID, the library version, a summary of task counts and job runtime, controller ``output``, sparse ``failures`` and ``artifacts`` arrays, and a ``profile``. Controller output uses plain JSON values.

``miaow::to_json()`` in ``miaow_io.hpp`` converts a ``caf::config_value`` to ``nlohmann::json``. Lists and dictionaries become JSON arrays and objects. Durations become strings of signed nanoseconds followed by ``ns``; URIs become strings.

``profile.units`` lists each unit's ID, label, and executor ID, including removed units. In multi-process runs, ``process_rank`` identifies the explicitly requested rank or the rank assigned on first dispatch. Units awaiting automatic placement omit this field.

``profile.operations`` lists distinct operation names in first-occurrence order. ``profile.columns`` names the fields in each ``profile.tasks`` row: task ID, unit ID, operation ID, status, dispatch offset, completion offset, execution start offset, and execution end offset. Rows follow task-ID order. Jobs with no tasks retain the column schema and any declared units.

Each completed record includes ``miaow_version``, captured when the library is built. This uses Git's description relative to a reachable version tag, such as ``v0.3.0-5-gabc1234-dirty``: the tag, number of additional commits, abbreviated commit hash, and ``-dirty`` for tracked edits. An exact clean tag reports only the tag; a history without a matching tag reports an abbreviated hash.

Builds without usable Git metadata retain the configured numeric version. Rebuilding refreshes the version without requiring a new CMake configuration.

.. note::

   CAF has a binary-deserialization limitation for null entries in ``caf::config_value`` lists and dictionaries, which also applies to structured task and job output. A null value for the entire output (``caf::config_value{}``) is supported.
