# Thin wrapper: CMakeLists.txt is the single list of sources and compiler flags.
# Builds with CMake into build/ and copies the executables to the repo root (as CLAUDE.md documents).
BUILD_DIR ?= build

all:
	cmake -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=Release
	cmake --build $(BUILD_DIR)
	find $(BUILD_DIR) -maxdepth 1 -type f -perm -u+x \( -name '*-mcp-server' -o -name 'mcp_test_runner_*' \) -exec cp {} . \;

test: all
	./mcp_test_runner_sqlite ./sqlite-mcp-server

clean:
	rm -rf $(BUILD_DIR)

.PHONY: all test clean
