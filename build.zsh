#!/bin/zsh
set -eu
cd -- "${0:A:h}"
out=${LSCHED_BUILD_DIR:-build}
mkdir -p -- "$out"
flags=(-std=c++20 -Wall -Wextra -Wpedantic -Werror -Isrc)
if [[ ${1:-} == release ]]; then
    flags+=(-O2)
else
    flags+=(-g -O1)
fi
case ${LSCHED_SANITIZE:-} in
    '') ;;
    address) flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer) ;;
    thread) flags+=(-fsanitize=thread -fno-omit-frame-pointer) ;;
    *) print -u2 'Unknown LSCHED_SANITIZE'; exit 2 ;;
esac
core=(src/core.cpp)
if [[ ${1:-} == core ]]; then
    clang++ "${flags[@]}" "${core[@]}" tests/core.cpp -o "$out/core"
    exit
fi
clang++ "${flags[@]}" src/*.cpp -o "$out/lsched"
if [[ ${1:-} == tests ]]; then
    clang++ "${flags[@]}" "${core[@]}" tests/core.cpp -o "$out/core"
    clang++ "${flags[@]}" -DLSCHED_TESTING src/*.cpp -o "$out/lsched-test"
    clang++ "${flags[@]}" tests/integration.cpp -o "$out/integration"
fi
