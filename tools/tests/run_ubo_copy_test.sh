#!/bin/sh
# Builds and runs ubo_copy_test.c on the host: the register blocks copy's three methods give the same bytes
# (runtime/src/ubo_copy.h). CC=aarch64-...-gcc runs the NEON path where a runner for it exists.
# Usage: tools/tests/run_ubo_copy_test.sh
set -e
cd "$(dirname "$0")/../.."
out=build/tests
mkdir -p $out
CC=${CC:-cc}
$CC -std=gnu11 -O2 -Wall -Wextra -Iruntime/src tools/tests/ubo_copy_test.c -o $out/ubo_copy_test
$out/ubo_copy_test
