#!/bin/sh
# Builds and runs vdec_test.c on the host: the vertex decoders and the recent plans table (runtime/src/gx_vdec.h),
# the compact vertex layouts checked against the reference decoder bit for bit.
# Usage: tools/tests/run_vdec_test.sh
set -e
cd "$(dirname "$0")/../.."
out=build/tests
mkdir -p $out
CC=${CC:-cc}
$CC -std=gnu11 -O2 -Wall -Wextra -Iruntime/include -Iruntime/src tools/tests/vdec_test.c -o $out/vdec_test
$out/vdec_test
