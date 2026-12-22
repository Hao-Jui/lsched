# lsched

`lsched` is a daemon-free macOS scheduler. Build with `./build.zsh` and run
the executable from `build/lsched`. Build for installation with
`./build.zsh release` (`-O2`). To build the plain C++ test executables,
use `./build.zsh tests`. `LSCHED_BUILD_DIR` sets the output directory.
`LSCHED_SANITIZE=address` enables ASan and UBSan. The production executable
has no MPI dependency.

```sh
export LSCHED_ROOT="$(mktemp -d)"
build/lsched run --lane example -J small --mem 200MiB -n 1 -c 1 -- /bin/sleep 1
build/lsched queue
build/lsched history
```

Use one private, owner-only state root for all managed work in a deployment.
The default is `~/.lsched`. Dispatcher files are owner-only and should be
published by atomic rename. In `priority.txt`, put one lane per line in
dispatch order. A line `baseline LANE` authorizes exclusive baseline
admission for that lane. The default configuration provisions 16 GiB,
12 declared CPUs, a 6 GiB large-job threshold, and one timing slot.

`-n` and `-c` declare the CPU budget. The submitted command controls
execution, threads, ranks and placement. Memory declarations govern
admission. The guard watches a 10 GiB total footprint cap. `-t` accepts
minutes, `MM:SS`, `HH:MM:SS`, and integer `s`, `m` or `h` suffixes.
Timing and baseline jobs require a limit of at most 15 minutes. Ordinary
jobs can omit it. Estimates are informational. `--disk` passes projected
GiB to the installed machine disk gate. Its default is 1 GiB.

`--exclusive` reserves the scheduler for one job. Timing and baseline
jobs request the same property. The dispatcher priority and normal
ageing rules govern queue order. The oldest aged job, wide or exclusive,
has its room held until it fits. A newer job still starts if it provably
ends first, or if it fits beside the protected job whatever the order in
which the running jobs end. An exclusive job therefore empties the pool,
and a wide job only as far as it needs. Cancelling the protected job
frees the room at once; if only its launcher is lost, the room is kept for
60 seconds so that the same job can be resubmitted. A running job without
`-t` that never ends blocks the protected job, and the room held for it,
for as long as it runs. `TIME`
measures elapsed execution from admission and `WAIT TIME` measures the
queue wait. The payload receives `LSCHED_EXCLUSIVE` (1 or 0) and
`LSCHED_DEADLINE_EPOCH` (UTC epoch seconds, empty for an unlimited job).
The guard enforces the deadline using a monotonic clock.

Use `lsched cancel ID` to remove a waiter or signal your live supervisor. A nested `run`
validates the current reservation and execs within it. Its declarations
must fit the immediate parent's CPU and memory envelope after charging
its live direct children. A grandchild consumes its parent's share.
A nested launch has a supervised token and record linked to the parent's
record under the existing transaction lock. It takes no queue slot or
machine charge of its own. Its share counts from staging through proven
closure, including unresolved orphans. The parent cannot retire with an
outstanding child. The live parent and its nested submitters must use the
same scheduler version. Launcher owners can opt into local MPI rank attachment
by exporting `LSCHED_RESERVATION` through the existing launcher and
prefixing each original rank argv with absolute-path `lsched attach --`.

By default an ordinary exit or a guard-driven stop can retire a job once
the supervisor has reaped the launcher and the dedicated job session is
empty. The supervisor closes the attachment gate, acquires the original
token inode exclusively, and checks process visibility and the absence of
live session/group members and sampled descendants while holding that
lock. After launcher exit the live supervisor re-probes until remaining
owners and actors drain.

A descendant can outlive the job if it both closes the inherited token
and leaves the job's group and session between roster samples. Deliberate
daemonisation can do this. Open MPI strips inherited descriptors from
ranks, so a reviewed MPI launch must use `attach`. Recognized MPI
launchers require an ownership declaration. Use `--strict-closure`, or
put `strict` on its own line in `ownership.txt`, to require a declaration
for every command.

This default rule is the supported policy on this machine; the search for
a stronger automatic rule is closed (2026-12-20). Without privilege macOS
offers no containment that is both complete and automatic: an environment
marker is lost by `env -i`, kqueue cannot track descendants (`NOTE_TRACK`
is unsupported), and a same-user process census holds clean jobs for
unrelated work. Supported workloads are therefore those whose processes
stay in the job's session or keep the inherited token: builds, test
suites, solver runs, scripts, and MPI launches that use `attach`. A job
that daemonises on purpose (double fork, `setsid`, token closed) is
outside the guarantee: declare it and run it under strict closure.

The built-in leaf declarations cover absolute `/bin/sleep`,
`/usr/bin/true`, and `/usr/bin/false`. In `ownership.txt`, a declaration
can list exact argv or start with `prefix` to allow one or more additional
arguments. Both forms require the exact absolute executable path. Use
quoted strings for arguments containing whitespace. For a reviewed MPI
controller with per-run arguments, use `prefix "/absolute/path/to/controller"`.
Declare a prefix only when the reviewed executable, every allowed argument
suffix and input, and all launch helpers and ranks honor the local token
and startup contract through exit. A prefix uses the same closure checks
as an exact declaration. Stage 1 uses the leaf contracts' enforceable
release limits for drain and backfill projections. An interrupted launch
under a local declaration may still need reconciliation.

A lost supervisor or incomplete closure leaves the reservation charged.
`queue --raw` displays the known evidence (guard and launcher PIDs, roster,
coverage, reason); plain `queue` is the readable summary. After establishing positive
termination evidence for the entire workload, the operator can run
`lsched reconcile ID --proof 'evidence and where it was verified'`.
Reconciliation records the attestation and requires an exclusive token
probe plus no known live or ambiguous actors from the current boot.
Malformed records require restoring the original record from evidence
before reconciliation. Keep the stable token inode and halt new
admissions while investigating state corruption.

Timing history records block boundaries, peers, pressure and swapouts.
The caller owns mirrored arm order, per-arm observations, analysis
thresholds and acceptance. See [migration](docs/migration.md) for cutover.

## Deferred

Automatic orphan termination, advanced cancellation, agent lifecycle
ties, persistent submission, RunController integration, dated reservations,
dependency graphs, preemption and any daemon.

## Legacy bridge arguments

Existing commands using `lsched run … -- lsched-legacy MINUTES WORKTREE --
PROGRAM …` retain the same argv and ownership requirements. The wrapper
launches the payload and prints the existing `RELEASED` receipt at exit.
See [migration](docs/migration.md) for the coordinated cutover.

## License

Copyright 2026 Hao-Jui Kuan

lsched is free software: you can redistribute it and/or modify it under the
terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version. It comes without any warranty. See [LICENSE](LICENSE).

SPDX-License-Identifier: GPL-3.0-or-later
