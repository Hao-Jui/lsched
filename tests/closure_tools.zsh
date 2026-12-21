#!/bin/zsh
set -eu
bin=${1:A}
probe=${2:A}
root=$(mktemp -d)
job=
trap 'if [[ -n $job ]]; then kill -TERM "$job" 2>/dev/null || true; wait "$job" || true; fi; rm -r -- "$root"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
export LSCHED_ROOT=$root/state
unset LSCHED_RESERVATION
cd -- "$root"
mkfifo "$root/input"
cat > build.ninja <<NINJA
rule cc
  command = /usr/bin/clang++ -x c++ -c - -o $root/toy.o < input
build toy.o: cc
NINJA
"$bin" run --disk 0 -- ninja -j1 > ninja.log 2>&1 &
job=$!
# Open both ends until Ninja has started, then close the writer to give clang EOF.
exec {source}<>input
cc=
ninja_id=
find_clang() {
    local p cmd
    for p in $(pgrep -P "$1"); do
        cmd=$(ps -p "$p" -o comm=)
        if [[ $cmd == *clang* ]]; then print -r -- "$p"; return 0; fi
        find_clang "$p" && return 0
    done
    return 1
}
for attempt in {1..80}; do
    ninja_id=$("$bin" queue --raw | awk '/ RUNNING / {split($0,a,"launcher="); print a[2]+0}')
    if [[ -n $ninja_id ]]; then
        cc=$(find_clang "$ninja_id") && break
    fi
    sleep .05
done
[[ -n $cc ]] || { cat ninja.log; exit 1; }
for pid in $ninja_id $cc; do
    ps -p "$pid" -o pid=,pgid=,comm=
    /usr/sbin/lsof -a -p "$pid" -d 71 || print -r -- "pid=$pid fd71 absent"
done
print -u $source -- 'int main() { return 0; }'
exec {source}>&-
wait "$job"
job=
[[ -f toy.o ]]
cat > CTestTestfile.cmake <<CTEST
add_test(probe "$probe" fd-report "$root/ctest-fd")
CTEST
"$bin" run --disk 0 -- ctest --output-on-failure
print -r -- "ctest test child $(cat ctest-fd)"
events=$("$bin" history)
[[ $(print -r -- "$events" | awk -F '\t' '$5 == "END" {++n} END {print n}') == 2 ]]
print -r -- "$events" | awk -F '\t' '$5 == "END"'
