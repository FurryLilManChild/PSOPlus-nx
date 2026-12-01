#!/bin/sh
# Builds and runs bench_fmt_test.c on the host: the graphics benchmark's recording format, RAM changes and a synthetic
# record and replay (runtime/src/bench_fmt.c).
# Usage: tools/tests/run_bench_fmt_test.sh
set -e
cd "$(dirname "$0")/../.."
out=build/tests
mkdir -p $out
CC=${CC:-cc}
$CC -std=gnu11 -O2 -Wall -Wextra -Iruntime/src tools/tests/bench_fmt_test.c runtime/src/bench_fmt.c -o $out/bench_fmt_test
$out/bench_fmt_test
