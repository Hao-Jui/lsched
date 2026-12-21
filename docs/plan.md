# LSCHED Stage 1 plan

One macOS C++20 executable, one Sol lane, and independent bootstrap builds
with the system SDK. The scheduler accepts explicit resource declarations
and passes the caller's execution arguments through unchanged.

| Files | Responsibility |
|---|---|
| `src/core.{hpp,cpp}` | Pure admission, cross-class ageing, priority, drain selection, and EASY backfill |
| `src/state.{hpp,cpp}` | State root, stable flock inodes, atomic publication, redo, and fail-closed recovery |
| `src/queue.{hpp,cpp}` | Waiters, tickets, priority reload, admission, and reservation transitions |
| `src/guard.{hpp,cpp}`, `src/process.{hpp,cpp}` | Existing guard, staged launch, roster, audit-token signals, drain, and release proof |
| `src/accounting.{hpp,cpp}` | Declared totals, hold intervals, history, and benchmark evidence |
| `src/main.cpp`, `build.zsh` | CLI, dispatcher operations, and one compiler invocation per binary |
| `tests/core.cpp`, `tests/integration.cpp`, `tests/mpi/` | Fixed-seed properties, lifecycle fault injection, and local Open MPI matrix |
| `README.md`, `docs/migration.md` | Operation, launch coverage, deferrals, and coordinated cutover |

The core uses integer bytes, declared CPUs, boot-relative monotonic time,
and numeric sequence IDs. `Request` carries class, resources, estimate,
hard limit, and the launch coverage needed for enforceable backfill.
`Reservation` carries its request, lifecycle state, and effective deadline.
`Waiter` carries ID, request, priority rank, age, and eligibility.
`Config` holds limits and ageing thresholds. `Observations` carries time,
pressure, disk and store verdicts. `Drain` records its head and the protected
start. `Decision` carries the result, hold reason, and current drain.

```cpp
Decision decide(const Config&, std::span<const Reservation>,
                std::span<const Waiter>, Id contender,
                const Observations&, std::optional<Drain> previous);
```

The private deployment root defaults to `~/.lsched`, with `LSCHED_ROOT`
for every fixture. Layout:

- `lock`, `config`, `priority.txt`, `ownership.txt`, and `sequence`.
- `waiting/<id>/{record,token}` and `live/<id>/{record,token}`.
  Tickets retain the wait sequence. Reservation tokens retain the inode.
- `stage/` for unpublished state, `retired/` for invalidated paths,
  and `pending` for idempotent transaction replay.
- `history/YYYY-MM.tsv` for append-only events with durable event IDs.

Hold the main lock for local state operations. Finish it before process
scans, external calls, spawning, or waiting. Acquire reservation, build
directory, then suite capacity. Launch behind a one-use gate, keep unknown
work charged, and require positive proof plus EX flock to retire a job.
Projected backfill protection includes teardown. When enforcement is lost or a
projection slips, room is held without a start time, unless jobs that may never
end leave none. The 4/30 thresholds decide when a waiter matures.

| Step | Commit |
|---|---|
| 1 | `docs: record stage 1 plan` |
| 2 | `feat: implement deterministic admission core` |
| 3 | `feat: persist queue and reservation state` |
| 4 | `feat: supervise jobs and attach local ranks` |
| 5 | `feat: expose scheduler commands and migration procedure` |
| 6 | `test: verify reservation invariants and MPI lifecycle` |

Use temporary roots, low-concurrency native tests, ASan/UBSan, and TSan
where applicable. Book real MPI through the legacy calendar outside the
test scripts. Keep receipts and remove generated builds and run cells.
Keep legacy writers and launchers in place through this lane. Report the
invariant, property, MPI and sanitizer results and any required ruling
before production cutover.
