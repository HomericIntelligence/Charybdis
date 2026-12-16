#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${ROOT_DIR}"

# Local wrapper mirroring scripts/lint.sh; CI's Static Analysis workflow runs
# the same CMake configure/build steps directly. A missing include-what-you-use
# aborts configure via the FATAL_ERROR in cmake/StaticAnalyzers.cmake.
echo "iwyu.sh: configuring (preset=debug, IWYU=ON)..."
if ! CC=clang CXX=clang++ uv run cmake --preset debug \
    -DCharybdis_ENABLE_CLANG_TIDY=OFF \
    -DCharybdis_ENABLE_CPPCHECK=OFF \
    -DCharybdis_ENABLE_IWYU=ON >/dev/null; then
  echo "iwyu.sh: cmake configure failed (preset=debug)." >&2
  exit 1
fi
echo "iwyu.sh: building (preset=debug)..."
# -Xiwyu --error makes any include-what-you-use suggestion a compile failure.
if ! uv run cmake --build --preset debug "$@"; then
  echo "iwyu.sh: FAILED — IWYU violations or build errors detected." >&2
  exit 1
fi
echo "iwyu.sh: OK — build completed with include-what-you-use enabled."
