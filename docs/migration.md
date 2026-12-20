# Coordinated scheduler cutover

Stage 1 delivers the scheduler and this procedure. Production cutover and
the Celephais launcher update require separate review and authorization.

1. Inventory all active worktrees and wrappers. Cover build boundaries
   including direct Ninja and CMake builds, suite and direct CTest
   boundaries, solver and regression MPI launchers, reference rebuilds,
   timing tools and Wolfram entry points. Confirm resource declarations,
   hard limits and local launch ownership for each managed route.
2. Stop legacy submissions. Drain actual active work, including helpers
   outside launcher groups, and verify termination. Resolve outstanding
   legacy exclusive windows and approved budget overrides with the
   dispatcher before resuming the corresponding work.
3. Switch launchers, builds, suites and timing tools together. Put
   `lsched run` at each top-level boundary and review the local rank
   attachment change. Acquire reservation, build-directory lock, then
   suite lock. Use existing build and suite serialization inside the
   reservation, with lock sites updated coherently. Nested work uses the
   covering parent reservation.
4. Disable all legacy write and submission paths, including older
   worktrees. Verify that an old invocation rejects or delegates and that
   every managed route reaches the same new writer before accepting
   production grants. Keep K = 1. Archive the drained calendar separately
   for historical readers. An importer adds no value after a verified drain.
5. Monitor holds, uncertainty and peer evidence in the queue and history.
   For rollback, stop new grants and drain or positively reconcile all
   admitted reservations before re-enabling legacy writers.

| Today's capability | LSCHED equivalent |
|---|---|
| Disk normal, warn, suspend-large, no-storage, emergency | Call the same installed disk gate with `--disk` before each admission attempt. Preserve its verdict and messages. |
| One admitted job at or above 6 GiB | Compare declared resources for every charged reservation, including orphans. |
| Per-directory build lock | Keep per-directory serialization in the build wrapper inside the reservation. Different directories can still build concurrently within the shared budget. |
| Suite lock | Keep suite serialization in its wrapper inside the reservation. Release it before making a separate top-level request. |
| Timing lock | `-p timing`, with a required hard limit and K = 1. The charge remains until release proof. |
| Exclusive window or full-machine booking | Dispatcher-authorized `-p baseline` provides on-demand exclusivity, with a required hard limit. Schedule future window intent with the dispatcher. |
| CPU and memory ceiling overrides | The provisional shared caps govern every request. Existing per-lane overrides and the 20 GiB/14 CPU special case require a separate policy decision before such work migrates. |
| Admission holds and messages | `HOLD` on disk, memory pressure, GiB, CPU, large-job limit, timing, baseline, priority, drain or corrupt state. Queue displays current wait information and history records reason changes. |

Legacy dated windows, planned calendar rows, per-lane ceiling overrides,
manual expiry and the old text/calendar format have no direct Stage 1
writer equivalent. Timing-tool load checks and per-leg samples remain in
the caller. The scheduler records block boundaries and machine counters.
A legacy rewrite can lose a concurrent append, so the handover uses a
single writer and a drained calendar.
