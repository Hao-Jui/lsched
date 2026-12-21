#!/bin/zsh
set -eu
bin=${1:A}
legacy=${2:A}/developer/calendar
bridge=${0:A:h:h}/contrib/lsched-legacy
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

run() {
    local label=$1 class=$2
    shift 2
    "$bin" run --lane bridge-test -J "$label" -p "$class" -t 20s --mem 512MiB -n 2 -c 1 --disk 0.25 -- \
        "$bridge" 2 "$worktree" -- "$@"
}
wait_text() {
    local file=$1 fragment=$2
    for attempt in {1..150}; do
        if [[ -f $file ]] && grep -Fq -- "$fragment" "$file"; then return; fi
        sleep .05
    done
    cat "$file" >&2
    return 1
}
active() {
    awk -v name="$1" -v now="$(date -u +%Y-%m-%dT%H:%MZ)" '
        $1 == "JOB" && $4 == "bridge-test" && $5 == name && $3 > now { found=1 }
        END { exit !found }
    ' "$CAL"
}
released() {
    if active "$1"; then print -u2 -- "booking still active: $1"; return 1; fi
    awk -v name="$1" '$1 == "JOB" && $4 == "bridge-test" && $5 == name && $6 == 0.5 && $7 == 2 {found=1}
         END {exit !found}' "$CAL"
}
finish() {
    local pid=$1 expected=$2 rc=0
    wait "$pid" || rc=$?
    jobs=(${jobs:#$pid})
    [[ $rc == $expected ]] || { print -u2 -- "expected status $expected, got $rc"; return 1; }
}

run grant job /bin/zsh -c 'print PAYLOAD; /bin/sleep 1' >"$root/grant" 2>&1 &
job=$!; jobs+=($job)
wait_text "$root/grant" PAYLOAD
active grant
finish $job 0
released grant
print 'bridge grant: active row carried 0.5 GiB and 2 CPUs, then released'

start=$(date -u +%Y-%m-%dT%H:%MZ)
end=$(date -u -v+2M +%Y-%m-%dT%H:%MZ)
print -r -- "JOB $start $end incumbent full 1 12" >> "$CAL"
run held job /bin/zsh -c 'print PAYLOAD' >"$root/held" 2>&1 &
job=$!; jobs+=($job)
wait_text "$root/held" 'HOLD cpu'
sleep 1.4
[[ $(grep -c 'HOLD cpu' "$root/held") == 1 ]]
! grep -q PAYLOAD "$root/held"
"$worktree/developer/calendar/release.zsh" incumbent full
finish $job 0
released held
print 'bridge HOLD then grant: one reason line, workload waited'

rc=0
run failed job /bin/zsh -c 'exit 7' >"$root/failed" 2>&1 || rc=$?
[[ $rc == 7 ]]
released failed
print 'bridge program failure: status 7, released'

lock=$CELEPHAIS_LOCK_PREFIX-timing.lock.d
mkdir "$lock"
run terminated timing /bin/zsh -c 'print PAYLOAD; /bin/sleep 10' >"$root/terminated" 2>&1 &
job=$!; jobs+=($job)
wait_text "$root/terminated" 'HOLD timing-lock'
! grep -q PAYLOAD "$root/terminated"
rmdir "$lock"
wait_text "$root/terminated" PAYLOAD
active terminated
[[ -s $lock/owner ]]
id=$("$bin" queue --raw | awk '/ RUNNING / && /name=terminated / {print $1}')
"$bin" cancel "$id"
finish $job 143
released terminated
[[ ! -e $lock ]]
print 'bridge TERM: honored the existing timing lock, released both on cancel'

payload='mkdir "$1/active" || exit 98
trap '\''rmdir "$1/active"'\'' EXIT
print -r -- "$2 start" >> "$1/overlap"
/bin/sleep 1
print -r -- "$2 end" >> "$1/overlap"'
run timing-a timing /bin/zsh -c "$payload" fixture "$root" a >"$root/timing-a" 2>&1 &
first=$!; jobs+=($first)
wait_text "$root/overlap" 'a start'
run timing-b timing /bin/zsh -c "$payload" fixture "$root" b >"$root/timing-b" 2>&1 &
second=$!; jobs+=($second)
finish $first 0
finish $second 0
[[ $(cat "$root/overlap") == $'a start\na end\nb start\nb end' ]]
released timing-a
released timing-b
[[ ! -e $lock ]]
"$bin" queue --raw | grep -F 'booked_cpu=0'
print 'two bridge timing jobs: serialized, both released'
