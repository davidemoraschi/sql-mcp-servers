#!/usr/bin/env bash
# Thin wrapper: CMakeLists.txt is the single list of sources and compiler flags.
# Builds with CMake into build/ and copies the executables to bin/, which the CI and CLAUDE.md expect.
set -e

if ! command -v cmake >/dev/null 2>&1; then
    echo "[ERROR] cmake not found in PATH." >&2
    exit 1
fi

echo "[INFO] Configuring CMake (Release) in build/..."
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release

mkdir -p bin
find build -maxdepth 1 -type f -perm -u+x \( -name '*-mcp-server' -o -name 'mcp_test_runner_*' \) -exec cp {} bin/ \;
echo "[SUCCESS] Executables copied to bin/:"
ls bin/
