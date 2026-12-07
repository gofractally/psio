#!/bin/sh
# Builds the bench natively and for wasm32-wasip1 and runs each RUNS times
# (default 3), writing one file per run into OUT with `uptime` before and
# after it.
#
#   CARGO_TARGET_DIR=<dir> OUT=<scratch dir> [PSITEST=<path>] [WASMTIME=<path>] ./run.sh
#
# native    the host binary
# psitest   the wasm module under psibase's psitest (psizam's wasmtime backend)
# wasmtime  the wasm module under the wasmtime CLI (Cranelift, compiled at start)
#
# Then: python3 summarize.py $OUT
set -eu
cd "$(dirname "$0")"
: "${CARGO_TARGET_DIR:?set CARGO_TARGET_DIR}"
: "${OUT:?set OUT to a scratch directory}"
export CARGO_BUILD_JOBS="${CARGO_BUILD_JOBS:-4}"
RUNS="${RUNS:-3}"
BATCH_MS="${BATCH_MS:-20}"
BATCHES="${BATCHES:-15}"
mkdir -p "$OUT"
cargo build --quiet --release --features pql,text,agql --bin bench
cargo build --quiet --release --features pql,text,agql --bin bench --target wasm32-wasip1
wasm="$CARGO_TARGET_DIR/wasm32-wasip1/release/bench.wasm"
one() { # name, command...
    name=$1; shift
    run=1
    while [ "$run" -le "$RUNS" ]; do
        file="$OUT/$name-$run.tsv"
        { echo "U	before	$(uptime)"; "$@" "$BATCH_MS" "$BATCHES"; echo "U	after	$(uptime)"; } > "$file"
        echo "$file"
        run=$((run + 1))
    done
}
one native "$CARGO_TARGET_DIR/release/bench"
if [ -n "${PSITEST:-}" ]; then
    # psitest keeps compiled modules under the user's cache directory: give it one of ours.
    one psitest env HOME="$OUT/psitest-home" "$PSITEST" "$wasm"
fi
if [ -n "${WASMTIME:-}" ]; then
    one wasmtime "$WASMTIME" run "$wasm"
fi
