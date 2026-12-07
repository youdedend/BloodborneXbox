#!/usr/bin/env bash
# Deterministic production-seam tests: compact resource requests, aliases,
# cross-slab V# lowering, budget rollback and fence-pinned lifetimes.
set -euo pipefail
cd "$(dirname "$0")/.."
flags=(-std=c++20 -O1 -g -fno-omit-frame-pointer -I. -Isrc -Iupstream/bbhost/src -Itests)
mode="${1:---sanitize}"
case "$mode" in
  --sanitize) flags+=(-fsanitize=address,undefined) ;;
  --normal) ;;
  *) echo "usage: $0 [--sanitize|--normal]" >&2; exit 2 ;;
esac
mkdir -p build
out="build/bbx_compact_${mode#--}"
"${CXX:-g++}" "${flags[@]}" \
  tests/main.cpp tests/budget_test.cpp tests/descriptors_test.cpp \
  tests/guest_mem_test.cpp tests/guest_binding_test.cpp tests/shaders_test.cpp \
  src/host/d3d12/bbx_budget.cpp src/host/d3d12/bbx_descriptors.cpp \
  src/host/d3d12/bbx_guest_mem.cpp src/host/d3d12/bbx_guest_root.cpp \
  src/host/d3d12/bbx_guest_binding.cpp src/host/d3d12/bbx_guest_path.cpp \
  src/host/d3d12/bbx_guest_vsharp.cpp src/host/d3d12/bbx_path_table.cpp \
  src/host/d3d12/bbx_cache.cpp upstream/bbhost/src/gcn/hlsl.cpp -o "$out"
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1 "$out"
