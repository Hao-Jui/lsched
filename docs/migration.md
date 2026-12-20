# Coordinated scheduler cutover

## Phase 1 — bridge while legacy users are active

1. Use one shared `lsched` root with K = 1. Keep the existing calendar
   and timing directory authoritative for mixed-session work. Each
   switched lane runs its build, solver, suite or timing program through
   `lsched run … -- lsched-legacy MINUTES WORKTREE -- PROGRAM …`. The
   wrapper books after admission and starts the payload after legacy
   grant. Keep booking durations sufficient for workload and teardown.
2. Keep per-directory build and suite locking in the payload. A suite
   wrapper should try the suite lock and unwind on failure during the
   bridge, since legacy callers can wait for calendar capacity while
   already holding that lock. A bridged timing payload delegates the
   timing directory to the bridge. Use reviewed rank attachment for
   managed MPI. Keep legacy exclusive windows and override workflows
   under dispatcher control during transition.
3. Check `queue` for scheduler holds and charged jobs. The bridge prints
   distinct legacy holds to the submitting lane. Before reconciling a
   failed reservation, verify the payload and its ranks are gone and
   inspect the corresponding legacy row and lock.

## Phase 2 — remove the bridge at the first quiet point

1. After the last legacy-only user has switched, pick a point with no
   active legacy bookings, locks or bridged jobs. Disable direct calendar
   writers together, including old worktrees and wrappers.
2. Remove `lsched-legacy MINUTES WORKTREE --` from invocations and retire
   the bridge. Keep the same state root, dispatch priority, accounting,
   class, resource declarations, build and suite locks, and MPI attachment.
   Timing continues with K = 1. Archive the old calendar for historical
   readers. No importer is needed.
3. If rolling back, first stop new admissions and verify that active
   jobs and locks have drained before resuming through the bridge.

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
During Phase 1 the bridge serializes its own calendar calls. Existing
legacy-only callers can still race a check, rewrite or append because
they bypass that lock. Their expiry and stale-lock behavior also remains
in effect until all callers switch.
