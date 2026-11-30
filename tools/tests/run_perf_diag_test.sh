#!/bin/sh
# Builds and runs perf_diag_test.c on the host: slow-second classification, numbered log sets, the profiler's
# counting table, area names and vertex format text (runtime/src/perf_diag.c).
# Usage: tools/tests/run_perf_diag_test.sh
set -e
cd "$(dirname "$0")/../.."
out=build/tests
mkdir -p $out
CC=${CC:-cc}
$CC -std=gnu11 -O2 -Wall -Wextra -Iruntime/src tools/tests/perf_diag_test.c runtime/src/perf_diag.c -o $out/perf_diag_test
$out/perf_diag_test
