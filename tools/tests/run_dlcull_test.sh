#!/bin/sh
# Builds and runs dlcull_test.c on the host: the GP side's skip of off-screen display lists (runtime/src/gx_dlcull.h):
# the bounds walk, the lists never skipped, the corner test, the key and the refresh.
# Usage: tools/tests/run_dlcull_test.sh
set -e
cd "$(dirname "$0")/../.."
out=build/tests
mkdir -p $out
CC=${CC:-cc}
$CC -std=gnu11 -O2 -Wall -Wextra -Iruntime/src tools/tests/dlcull_test.c -o $out/dlcull_test -lm
$out/dlcull_test
