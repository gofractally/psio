#!/bin/sh
# The service as a .wasm (wasm32-unknown-unknown, cdylib) with each engine:
# raw, after `wasm-opt -Oz`, and each of those gzipped (-9).
#
#   CARGO_TARGET_DIR=<dir> OUT=<scratch dir> ./sizes.sh
#
# Prints tab-separated: profile, variant, raw, raw gzip, wasm-opt -Oz, -Oz gzip.
set -eu
cd "$(dirname "$0")"
: "${CARGO_TARGET_DIR:?set CARGO_TARGET_DIR}"
: "${OUT:?set OUT to a scratch directory}"
WASM_OPT="${WASM_OPT:-wasm-opt}"
export CARGO_BUILD_JOBS="${CARGO_BUILD_JOBS:-4}"
# The wasm features rustc's wasm32-unknown-unknown target emits by default.
FEATURES="--enable-bulk-memory --enable-sign-ext --enable-mutable-globals --enable-nontrapping-float-to-int --enable-multivalue --enable-reference-types"
mkdir -p "$OUT"
printf 'profile\tvariant\traw\traw.gz\twasm-opt -Oz\t-Oz.gz\n'
for profile in size release; do
    for variant in none pql agql text pql,agql; do
        if [ "$variant" = none ]; then features=""; else features="--features $variant"; fi
        cargo build --quiet --lib --profile "$profile" --target wasm32-unknown-unknown $features
        name=$(echo "$variant" | tr , +)
        raw="$OUT/service-$profile-$name.wasm"
        cp "$CARGO_TARGET_DIR/wasm32-unknown-unknown/$profile/pql_vs_graphql_bench.wasm" "$raw"
        "$WASM_OPT" -Oz $FEATURES "$raw" -o "$raw.oz.wasm"
        printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$profile" "$variant" \
            "$(wc -c < "$raw" | tr -d ' ')" "$(gzip -9 -n < "$raw" | wc -c | tr -d ' ')" \
            "$(wc -c < "$raw.oz.wasm" | tr -d ' ')" "$(gzip -9 -n < "$raw.oz.wasm" | wc -c | tr -d ' ')"
    done
done
