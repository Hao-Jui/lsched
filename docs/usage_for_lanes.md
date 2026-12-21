# Running a Celephais lane through the bridge

Use the dispatcher's installed `lsched` and `lsched-legacy`. Set `W` to your
worktree, `B` to its build directory, `L` to your lane, and `DECK` to the
input file. Use unique job names and budget the full workload and cleanup.
For `machine = "mini"`, the dispatcher reviews rank attachment and adds
`prefix "/absolute/path/to/bin/celephais"` to `ownership.txt` for the
controller. Bridged MPI commands need a separate declaration for their argv.

```zsh
# Build
lsched run --lane "$L" -J build-01 -n 1 -c 1 --mem 2GiB --disk 3 -t 10m -- \
  lsched-legacy 12 "$W" -- "$W/developer/build_lock.zsh" -j 1 -C "$B" evolution

# Solver
lsched run --lane "$L" -J solve-01 -n 2 -c 1 --mem 4GiB --disk 1 -t 8m -- \
  lsched-legacy 10 "$W" -- "$W/apps/submission_scripts/celephais_run_solve.sh" \
  2 1 "$B/libexec/celephais/evolution" "$DECK"

# Timing leg, with exclusive admission in lsched
lsched run --lane "$L" -J timing-01 -p timing -t 5m -n 2 -c 1 --mem 4GiB --disk 1 -- \
  lsched-legacy 7 "$W" -- "$W/apps/submission_scripts/celephais_run_solve.sh" \
  2 1 "$B/libexec/celephais/evolution" "$DECK"

# Suite, trying the shared suite directory once before starting CTest
lsched run --lane "$L" -J suite-01 -n 1 -c 2 --mem 5GiB --disk 1 -t 8m -- \
  lsched-legacy 10 "$W" -- /bin/zsh -c '
    lock=${CELEPHAIS_LOCK_PREFIX:-/tmp/Celephais}-suite.lock.d
    mkdir -- "$lock" || exit 75
    trap "rm -f -- ${(q)lock}/pid; rmdir -- ${(q)lock}" EXIT
    trap "exit 130" INT
    trap "exit 143" TERM HUP
    print $$ > "$lock/pid" || exit 1
    ctest --test-dir "$1" -j 2 --output-on-failure' suite "$B"
```

Submit every run whose wall or CPU time enters a decision with `-p timing`
(limit at most 15 minutes). It waits for the running jobs to end and then has
the machine alone, so group the measurement pairs in few jobs. Do not cancel it
because it waits, and do not rerun it as an ordinary job.

`lsched queue` prints a table of live jobs (state, class, lane, name, CPUs,
memory, elapsed time, limit), queued waiters with what they wait for, and the
machine totals against the caps. TIME measures execution from admission.
WAIT TIME measures time in the queue. Scripts can read `lsched queue --raw`
for individual `key=value` fields and machine totals. A waiting job holds
no resources. Cancel a queued or live job with `lsched cancel ID`.
For ORPHAN, inspect `lsched history` and ask the dispatcher to reconcile
after verifying the whole workload ended.
