#!/usr/bin/env bash
# Configure + build the C++ library, CLI and unit tests (needs cmake, a C++17 compiler and GoogleTest).
set -euo pipefail
cd "$(dirname "$0")/.."
cmake -S . -B build ${GENERATOR:+-G "$GENERATOR"} -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu)"
