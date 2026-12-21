# Scheduler cutover

1. Install the new lsched executable by atomic rename. Both versions can read
   the shared records, transaction journal, sequence, tokens, configuration
   and history. The new scheduler drains other reservations before starting
   any timing job. An old timing reservation also blocks new admissions until
   it retires. Old supervisors and bridge instances finish with their original
   code.
2. Migrate direct calendar users and tools that take the legacy timing
   directory. Have measurement callers use `-p timing` or `--exclusive`.
   Keep the per-build-directory mutex and suite mutex. Continue to use the
   installed disk gate through lsched and reviewed rank attachment for MPI.
   Apply caller patches to the relevant worktrees before their next use.
3. Replace the bridge by atomic rename after calendar-only submissions have
   migrated. Preserve the bridge path and literal arguments used in ownership
   declarations. Jobs launched through the replacement have no calendar rows.
   The bridge prints the same `RELEASED` line when the payload ends. Use
   `LSCHED_DEADLINE_EPOCH` for the execution deadline and `lsched history`
   for scheduler receipts.
4. For rollback, stop new submissions using the new flags or environment.
   Restore caller patches and the original bridge and scheduler as needed
   using the saved copies. Existing supervisors continue to own their jobs
   and retain their tokens. The old scheduler regards each new top-level
   exclusive reservation as occupying the whole CPU pool until it retires.

A remaining old bridge instance books, waits and releases using the old
calendar and locks. A new ordinary job waits while the scheduler sees an
old timing reservation. A lock directory alone does not affect the new
scheduler or bridge. A timing reservation already overlapping an ordinary
job at cutover retains its original overlap until the jobs finish. The new
scheduler prevents additional admissions during that timing reservation.

| Capability | lsched behavior |
|---|---|
| Disk tiers | Call the installed disk gate with `--disk` before admission. |
| One job at or above 6 GiB | Compare declared memory for all charged top-level reservations. |
| Per-directory build mutex and suite mutex | Remain with the caller to serialize access to their respective resources. |
| Timing isolation | `-p timing` requests exclusive admission and a hard limit of at most 15 minutes. |
| Full-machine isolation at a different class or priority | `--exclusive` requests the same admission property. |
| Dated calendar windows and ceiling overrides | Retired with the calendar. |
