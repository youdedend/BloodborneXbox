#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Portable bake handoff/telemetry/checkpoint regressions. No Xbox or DXC implied.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"
mkdir -p build
flags=(-std=c++20 -O1 -g0 -Wall -Wextra -Werror -pthread -I. -Isrc -Itests)
if [[ "${1:-}" == --sanitize ]]; then
    flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer)
fi
"${CXX:-g++}" "${flags[@]}" tests/main.cpp tests/shader_bake_test.cpp \
    src/host/d3d12/bbx_shader_bake.cpp src/host/d3d12/bbx_shader_cache.cpp \
    src/host/d3d12/bbx_cache.cpp src/host/d3d12/bbx_quarantine.cpp \
    -o build/shader_bake_tests
ASAN_OPTIONS=detect_leaks=1 ./build/shader_bake_tests
