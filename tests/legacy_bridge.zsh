#!/bin/zsh
set -eu
bin=${1:A}
legacy=${2:A}/developer/calendar
bridge=${3:-${0:A:h:h}/contrib/lsched-legacy}
old_bin=${4:-}
old_bridge=${5:-}
root=$(mktemp -d)
jobs=()
cleanup() {
    for job in $jobs; do kill -TERM "$job" 2>/dev/null || true; done
    for job in $jobs; do wait "$job" || true; done
    rm -r -- "$root"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
if [[ -n ${LSCHED_RESERVATION:-} ]]; then
    integer outer_token=71
    exec {outer_token}>&-
fi
unset LSCHED_RESERVATION ADMIT_BUDGET
export LSCHED_ROOT=$root/state CAL=$root/calendar CELEPHAIS_LOCK_PREFIX=$root/private
worktree=$root/worktree
mkdir -p "$worktree/developer/calendar" "$root/bin"
export PATH=$root/bin:$PATH
print -- '# isolated bridge fixture' > "$CAL"
sed "s@/tmp/Celephais-timing.lock.d@$CELEPHAIS_LOCK_PREFIX-timing.lock.d@g" "$legacy/admit.zsh" > "$worktree/developer/calendar/admit.zsh"
cp "$legacy/release.zsh" "$worktree/developer/calendar/release.zsh"
cat >"$root/bin/machine-disk-gate" <<'GATE'
#!/bin/zsh
[[ $1 == 0.25 ]] || exit 1
print 'DISK normal fixture'
GATE
chmod +x "$root/bin/machine-disk-gate" "$worktree/developer/calendar/"*.zsh

submit() {
    local scheduler=$1 wrapper=$2 label=$3 class=$4
    shift 4
    "$scheduler" run --lane bridge-test -J "$label" -p "$class" -t 20s --mem 512MiB -c 2 --disk 0.25 -- \
        "$wrapper" 2 "$worktree" -- "$@"
}
start() {
    local label=$3
    submit "$@" >"$root/$label.log" 2>&1 &
    job=$!
    jobs+=($job)
}
wait_text() {
    local file=$1 fragment=$2
    for attempt in {1..200}; do
        if [[ -f $file ]] && grep -Fq -- "$fragment" "$file"; then return; fi
        sleep .05
    done
    cat "$file" >&2
    return 1
}
finish() {
    local pid=$1 expected=$2 rc=0
    wait "$pid" || rc=$?
    jobs=(${jobs:#$pid})
    [[ $rc == $expected ]] || { print -u2 -- "expected status $expected, got $rc"; return 1; }
}

payload='print PAYLOAD; until [[ -e $1 ]]; do sleep .05; done'
lock=$CELEPHAIS_LOCK_PREFIX-timing.lock.d
start "$bin" "$bridge" ordinary job /bin/zsh -c "$payload" fixture "$root/go-ordinary"
ordinary=$job
wait_text "$root/ordinary.log" PAYLOAD
start "$bin" "$bridge" timing timing /bin/zsh -c "$payload" fixture "$root/go-timing"
timing=$job
wait_text "$root/timing.log" 'HOLD 2 exclusive'
view=$("$bin" queue --raw)
[[ $view == *'2 WAITING timing'* && $view == *'booked_cpu=2 booked_GiB=0.5 jobs=1'* ]]
[[ ! -d $lock ]]
touch "$root/go-ordinary"
finish "$ordinary" 0
wait_text "$root/timing.log" PAYLOAD
start "$bin" "$bridge" peer job /bin/zsh -c 'print PAYLOAD'
peer=$job
wait_text "$root/peer.log" 'HOLD 3 exclusive'
view=$("$bin" queue --raw)
[[ $view == *'3 WAITING job'* && $view == *'booked_cpu=2 booked_GiB=0.5 jobs=1'* ]]
[[ ! -d $lock && $(<"$CAL") == '# isolated bridge fixture' ]]
touch "$root/go-timing"
finish "$timing" 0
finish "$peer" 0
for label in ordinary timing peer; do
    grep -Eq "^RELEASED bridge-test $label at [0-9TZ:-]+$" "$root/$label.log"
done
print 'bridge timing: drained incumbent, queued peer uncharged, kept receipt and no calendar rows'

mkdir "$lock"
start "$bin" "$bridge" ignore-old-lock job /bin/zsh -c 'print PAYLOAD; exit 7'
finish "$job" 7
grep -qx PAYLOAD "$root/ignore-old-lock.log"
rmdir "$lock"
start "$bin" "$bridge" terminated job /bin/zsh -c "$payload" fixture "$root/no-release"
terminated=$job
wait_text "$root/terminated.log" PAYLOAD
id=$("$bin" queue --raw | awk '/ RUNNING / && /name=terminated / {print $1}')
"$bin" cancel "$id"
finish "$terminated" 143
grep -q '^RELEASED bridge-test terminated at ' "$root/terminated.log"
"$bin" queue --raw | grep -F 'booked_cpu=0'
print 'bridge exit and TERM: propagated status, printed receipt, ignored unowned legacy lock'

if [[ -n $old_bin && -n $old_bridge ]]; then
    # Old timing and old post-admission waiter survive the binary swap.
    start "$old_bin" "$old_bridge" old-timing timing /bin/zsh -c "$payload" fixture "$root/go-old-timing"
    old_timing=$job
    wait_text "$root/old-timing.log" PAYLOAD
    [[ -f $lock/owner ]]
    start "$old_bin" "$old_bridge" old-held job /bin/zsh -c "$payload" fixture "$root/go-old-held"
    old_held=$job
    wait_text "$root/old-held.log" 'HOLD timing-lock'
    legacy_id=$("$old_bin" queue --raw | awk '/ RUNNING / && /name=old-held / {print $1}')
    start "$bin" "$bridge" new-job job /bin/zsh -c "$payload" fixture "$root/go-new-job"
    new_job=$job
    wait_text "$root/new-job.log" 'exclusive'
    [[ $(<"$root/new-job.log") != *PAYLOAD* ]]
    "$bin" queue --raw | grep -F "name=old-held"
    [[ -f $lock/owner ]]
    touch "$root/go-old-timing"
    finish "$old_timing" 0
    wait_text "$root/old-held.log" PAYLOAD
    wait_text "$root/new-job.log" PAYLOAD
    "$old_bin" queue --raw | grep -F 'name=new-job'
    [[ -z $(awk '$1 == "JOB" && $5 == "new-job"' "$CAL") && ! -d $lock ]]
    touch "$root/go-new-job" "$root/go-old-held"
    finish "$new_job" 0
    finish "$old_held" 0
    "$bin" history | grep -F -- "$legacy_id"'-' | grep -F $'\tEND\t'

    # New binary with the old wrapper, before the dispatcher replaces it.
    start "$bin" "$old_bridge" new-binary-old-wrapper timing /bin/zsh -c "$payload" fixture "$root/go-mid"
    midpoint=$job
    wait_text "$root/new-binary-old-wrapper.log" PAYLOAD
    [[ -f $lock/owner ]]
    touch "$root/go-mid"
    finish "$midpoint" 0
    [[ ! -d $lock ]]

    # An old submitter sees the full CPU fence while the new job executes.
    start "$bin" "$bridge" new-timing timing /bin/zsh -c "$payload" fixture "$root/go-new-timing"
    new_timing=$job
    wait_text "$root/new-timing.log" PAYLOAD
    start "$old_bin" "$old_bridge" old-after job /bin/zsh -c 'print PAYLOAD'
    old_after=$job
    wait_text "$root/old-after.log" 'cpu'
    view=$("$old_bin" queue --raw)
    [[ $view == *'booked_cpu=12 booked_GiB=0.5 jobs=1'* && $view == *'WAITING job lane=bridge-test name=old-after'* ]]
    [[ ! -d $lock ]]
    touch "$root/go-new-timing"
    finish "$new_timing" 0
    finish "$old_after" 0
    for scheduler in "$old_bin" "$bin"; do
        "$scheduler" queue --raw | grep -F 'booked_cpu=0'
        "$scheduler" history | grep -F $'\tEND\t' | grep -F $'\told-after\t'
    done
    print 'mixed state: old then new, new then old, and new binary with old wrapper all retired cleanly'
fi
