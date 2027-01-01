#!/usr/bin/env sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Short libFuzzer + ASan + UBSan sprint against src/config/toml.c.
# Usage: ./tools/fuzz-toml.sh [seconds]
set -eu

SECONDS_TO_RUN="${1:-15}"
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"

if ! command -v clang >/dev/null 2>&1; then
    echo "fuzz-toml: clang not found" >&2
    exit 1
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/woodland-fuzz-toml.XXXXXX")"
BIN="$TMP_DIR/fuzz_toml"
CORPUS="$TMP_DIR/corpus"
ARTIFACT_DIR="$TMP_DIR/artifacts"
mkdir -p "$CORPUS" "$ARTIFACT_DIR"

cleanup() {
    if [ "${KEEP_TMP:-0}" -eq 0 ]; then
        rm -rf "$TMP_DIR"
    fi
}
KEEP_TMP=0
trap cleanup EXIT

for d in valid invalid edge; do
    if [ -d "$REPO_ROOT/tests/corpus/toml/$d" ]; then
        cp "$REPO_ROOT/tests/corpus/toml/$d"/*.toml "$CORPUS/" 2>/dev/null || true
    fi
done

clang -O1 -g -Wall -Wextra -Werror \
    -D_POSIX_C_SOURCE=200809L \
    -fsanitize=fuzzer,address,undefined \
    -fno-omit-frame-pointer \
    -I"$REPO_ROOT/src/config" \
    "$REPO_ROOT/tests/fuzz/fuzz_toml.c" \
    "$REPO_ROOT/src/config/toml.c" \
    -o "$BIN"

export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:halt_on_error=1:abort_on_error=1}"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}"

set +e
if command -v setarch >/dev/null 2>&1 && setarch "$(uname -m)" -R true 2>/dev/null; then
    setarch "$(uname -m)" -R "$BIN" "$CORPUS" \
        -artifact_prefix="$ARTIFACT_DIR/" \
        -max_len=8192 \
        -max_total_time="$SECONDS_TO_RUN"
    rc=$?
else
    "$BIN" "$CORPUS" \
        -artifact_prefix="$ARTIFACT_DIR/" \
        -max_len=8192 \
        -max_total_time="$SECONDS_TO_RUN"
    rc=$?
fi
set -e

if [ "$rc" -ne 0 ]; then
    KEEP_TMP=1
    echo "fuzz-toml: failed (rc=$rc); artifacts preserved in $TMP_DIR" >&2
    exit "$rc"
fi
echo "fuzz-toml: clean (${SECONDS_TO_RUN}s)"
