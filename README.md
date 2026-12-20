# lsched

`lsched` is a daemon-free macOS scheduler. Build with `./build.zsh` and run
the executable from `build/lsched`. To build the plain C++ test executables,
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

Use `lsched cancel ID` to signal your live supervisor. A nested `run`
validates the current reservation and execs within it. Its declarations
must fit the parent's envelope, including overlapping siblings. If a
nested operation needs a separate booking or enforcement, put it outside
that reservation. Launcher owners can opt into local MPI rank attachment
by exporting `LSCHED_RESERVATION` through the existing launcher and
prefixing each original rank argv with absolute-path `lsched attach --`.

Automatic clean release requires a verified local launch contract. The
built-in leaf contracts apply to absolute `/bin/sleep`, `/usr/bin/true`
and `/usr/bin/false`. For another command, the deployment operator may
place its exact absolute argv on one line of `ownership.txt`, using
C++ quoted-string syntax for arguments with whitespace. Only certify a
local invocation whose executable, inputs, launch helpers, ranks, nested
commands and descendants satisfy the token and startup contract through
exit. Keep the certified invocation and its inputs under deployment
control. Local MPI support needs separate launcher review at cutover.
The leaf contracts also establish closure after a forced stop. Stage 1
uses those enforceable release limits for drain and backfill projections.
A local certification can allow normal release while an interrupted
launch still needs reconciliation.

A lost supervisor or incomplete closure leaves the reservation charged.
`queue` displays the known evidence. After establishing positive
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
