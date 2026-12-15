#!/bin/bash
#
# Fuzz libstaticdb2 with AddressSanitizer + UndefinedBehaviorSanitizer + LeakSanitizer.  No database needed.
#
#   test/fuzz/run-fuzz.sh [--iters N] [--seed N] [--target parsers|server|api|all]
#   test/fuzz/run-fuzz.sh --one SEED          replay one failing iteration
#
# The seed of the iteration being run is kept in target/fuzz.last; after a crash that is the seed to replay.
set -euo pipefail
cd "$(dirname "$0")/../.."

mkdir -p target
gcc -std=gnu11 -g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined \
    -Wall -Wextra -Iinclude -Isrc \
    -o target/fuzz_driver test/fuzz/fuzz_driver.c \
    src/api.c src/handles.c src/fdoca.c src/sqlca.c src/drda.c src/dss.c src/ddm.c src/ccsid.c src/buf.c src/net.c -lm

export ASAN_OPTIONS="detect_leaks=1:abort_on_error=0:exitcode=86:allocator_may_return_null=1"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"
set +e
target/fuzz_driver --last-file target/fuzz.last "$@"
rc=$?
set -e
if [ $rc -ne 0 ]; then
    echo "FUZZ FAILURE (exit $rc), last seed: $(cat target/fuzz.last 2>/dev/null)   replay: test/fuzz/run-fuzz.sh --one $(cat target/fuzz.last 2>/dev/null)" >&2
fi
exit $rc
