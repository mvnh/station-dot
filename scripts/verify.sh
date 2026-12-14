#!/usr/bin/env bash
# Usage:
#   ./scripts/verify.sh                # host configure (if needed) + build + all CTest tests
#   ./scripts/verify.sh <ctest-regex>  # host build + matching CTest tests
#   ./scripts/verify.sh cross          # cross-compile static aarch64-linux-musl binary for Plum
set -uo pipefail
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"
cd "$(git rev-parse --show-toplevel)" || exit 2

mode="${1-}"

if [[ ! -f CMakeLists.txt ]]; then
  echo "verify: CMakeLists.txt not found yet (nothing to build)"
  exit 0
fi

if [[ "$mode" == "cross" ]]; then
  if [[ ! -f cmake/aarch64-linux-musl.cmake ]]; then
    echo "verify: cmake/aarch64-linux-musl.cmake not found"
    exit 1
  fi
  cmake -S . -B build-plum -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-musl.cmake \
    -DCMAKE_BUILD_TYPE=Release \
    -DDOT_STATION_BUILD_TESTS=OFF || exit $?
  cmake --build build-plum || exit $?
  echo "cross build: ok"
  exit 0
fi

if [[ ! -d build-host ]]; then
  cmake -S . -B build-host -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug \
    -DDOT_STATION_BUILD_TESTS=ON || exit $?
fi

cmake --build build-host || exit $?

ctest_args=(--test-dir build-host --output-on-failure)
if [[ -n "$mode" ]]; then
  ctest_args+=(-R "$mode")
fi

ctest "${ctest_args[@]}"
code=$?
echo "ctest exit: $code"
exit $code
