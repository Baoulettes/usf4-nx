#!/usr/bin/env bash
# Builds usf4.nro for Switch 2. Run from anywhere; stops at the first error.
set -euo pipefail
cd "$(dirname "$0")/../.."
export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"

[ -f sdk/out/.thirdparty ] || { python3 tools/fetch_thirdparty.py; mkdir -p sdk/out; touch sdk/out/.thirdparty; }
cmake -S sdk -B out/host -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_C_FLAGS=-march=x86-64-v2 -DCMAKE_CXX_FLAGS=-march=x86-64-v2
cmake --build out/host --target rexglue
# codegen does not notice template changes: drop output made from an older one
pch=app/generated/default/usf4_pch.h
if [ -f "$pch" ] && ! grep -q 'rex_s2_guest((u32)(r)' "$pch"; then rm -rf app/generated/default; fi
bash tools/codegen.sh
grep -q 'rex_s2_guest((u32)(r)' "$pch" || { echo "error: $pch lacks the Switch 2 translation"; exit 1; }
cmake -S app -B out/s2 -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/tools/switch/cmake/switch2-devkitA64.cmake" \
  -DSA2_GLSLANG_VALIDATOR="$(command -v glslangValidator)" \
  -DDEVKITPRO="$DEVKITPRO" -DUSF4_SWITCH_LTO=OFF
cmake --build out/s2 -j "${JOBS:-6}"
