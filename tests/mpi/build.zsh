#!/bin/zsh
set -eu
cd -- "${0:A:h}/../.."
out=${LSCHED_BUILD_DIR:-build}
mkdir -p -- "$out"
mpic++ -std=c++20 -O1 -g tests/mpi/rank.cpp -o "$out/mpi-rank"
clang++ -std=c++20 -O1 -g -dynamiclib tests/mpi/fork_edge.cpp -o "$out/mpi-fork-edge.dylib"
