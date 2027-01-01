#!/usr/bin/env bash
set -euo pipefail

# Build and run libtribe's libFuzzer targets in an isolated Clang + ASan/UBSan build tree.
# Usage:
#   bash ci/fuzz.sh [seconds] [target]
# Examples:
#   bash ci/fuzz.sh 600             # Fuzz all targets (address, protocol, seal, engine) for 600s each
#   bash ci/fuzz.sh 600 protocol    # Fuzz only fuzz_protocol for 600s

export CC=${CC:-clang}
export CXX=${CXX:-clang++}

seconds=${1:-600}
selected=${2:-all}
[[ $seconds =~ ^[1-9][0-9]*$ ]] || { echo "Expected a positive time limit in seconds" >&2; exit 2; }

case "$selected" in
    all) targets=(address protocol seal engine) ;;
    address|protocol|seal|engine) targets=("$selected") ;;
    *) echo "Unknown fuzz target '$selected' (expected: all, address, protocol, seal, engine)" >&2; exit 2 ;;
esac

out=${FUZZ_OUT_DIR:-build/fuzz}
build="$out/build/RelWithDebInfo"

bash ci/export-deps.sh

conan install . -of "$out" --build=missing \
    -s build_type=RelWithDebInfo \
    -s compiler.cppstd=23 \
    -c tools.build:skip_test=True

cmake -S . -B "$build" -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_CXX_STANDARD=23 \
    -DCMAKE_TOOLCHAIN_FILE=generators/conan_toolchain.cmake \
    -DTRIBE_BUILD_FUZZERS=ON \
    -DTRIBE_BUILD_TESTS=OFF \
    -DTRIBE_BUILD_EXAMPLES=OFF \
    -DPKG_CONFIG=OFF

cmake --build "$build" --target fuzzers --parallel

mkdir -p "$out/seeds" "$out/failures"
"$build/bin/tribe-fuzz-corpus" "$out/seeds"

for target in "${targets[@]}"; do
    corpus_dir="$out/corpus/$target"
    fail_dir="$out/failures/$target"
    mkdir -p "$corpus_dir" "$fail_dir"

    max_len=4096
    case "$target" in
        address)  max_len=256 ;;
        protocol) max_len=2048 ;;
        seal)     max_len=2048 ;;
        engine)   max_len=4096 ;;
    esac

    echo "=== Fuzzing fuzz_${target} for ${seconds}s (max_len=${max_len}) ==="
    "$build/bin/fuzz_${target}" \
        -max_total_time="$seconds" \
        -max_len="$max_len" \
        -timeout=10 \
        -rss_limit_mb=2048 \
        -print_final_stats=1 \
        -artifact_prefix="${fail_dir}/" \
        "$corpus_dir" "$out/seeds/$target"
done
