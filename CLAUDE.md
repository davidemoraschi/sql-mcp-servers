# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this repo is

Native C11 MCP (Model Context Protocol) servers over stdio, one executable per database: SQLite, PostgreSQL, Snowflake, BigQuery, and AWS Athena, plus an AWS Glue job-monitoring server. Each executable speaks JSON-RPC 2.0 on stdin/stdout and is launched by an MCP host (Claude Desktop, Claude Code). The Snowflake, BigQuery, and Athena servers are optional on Linux: they are built only when libcurl is found.

## Build

Scripts and build systems produce output in different places. Use the one that matches your platform.

- **Linux, scripted:** `./build.sh` runs CMake in `build/` and copies the binaries to `bin/`. It needs `cmake`; Snowflake, BigQuery, and Athena are built only when CMake finds libcurl.
- **Linux, Makefile:** `make` runs the same CMake build and copies the binaries to the repo root (not `bin/`). `make clean` removes `build/`.
- **Windows, scripted:** `build.bat` runs CMake in `build\` and copies the binaries to `bin\`. Run it from a Developer Command Prompt so `cmake` and the MSVC toolchain are on the PATH.
- **CMake (any platform):** `cmake -S . -B build && cmake --build build --config Release`. CMake also builds the Athena crypto unit-test runner (`mcp_test_runner_athena`).

`CMakeLists.txt` is the only list of sources and compiler flags. The three scripts are thin wrappers around it, so add new sources there. Scripts and CI expect `bin/`. There is no lint step and no formatter config in the repo.

## Test

Tests are integration tests. Each runner spawns a server binary, sends JSON-RPC requests over pipes, and checks the responses. The runners take the server path as `argv[1]`.

```bash
# SQLite (Chinook DB from https://github.com/lerocha/chinook-database/releases/download/v1.4.5/Chinook_Sqlite.sqlite)
SQLITE_DB_PATH=/path/to/Chinook_Sqlite.sqlite ./bin/mcp_test_runner_sqlite ./bin/sqlite-mcp-server

# PostgreSQL (needs a reachable server; CI uses localhost/testdb/postgres)
PGHOST=localhost PGPORT=5432 PGDATABASE=testdb PGUSER=postgres PGPASSWORD=postgres \
  ./bin/mcp_test_runner_postgres ./bin/postgres-mcp-server

# Athena SigV4/SHA-256 unit tests (CMake build only)
./build/mcp_test_runner_athena
```

- **Running a single test:** the runners have no filter. They run every `TC-NN` case in sequence. To run one case, comment out the others in the runner file (`src/sqlite/test_runner_sqlite.c` or `src/postgres/test_runner_postgres.c`) and rebuild.
- **No automated tests** for Snowflake, BigQuery, or Athena. These need real cloud accounts. To try a request by hand, pipe one JSON line into the server, for example `echo '{"jsonrpc":"2.0","id":1,"method":"tools/list"}' | ./bin/sqlite-mcp-server`. `doc/how to test mcp servers.txt` has a worked example.
- CI (`.github/workflows/ci.yml`) runs the SQLite and PostgreSQL suites on Linux and Windows, both for the script build and the CMake build.

## Architecture

**One binary, one backend, shared front end.** Each server is `src/<backend>/main_<backend>.c` plus the shared layer in `src/shared/`, linked together with one backend's implementation:

- `src/shared/mcp_loop.c`: reads one JSON-RPC message per line from stdin and dispatches by method (`initialize`, `server/discover`, `tools/list`, `tools/call`, `ping`).
- `src/shared/json_rpc.c`: the project's own JSON parser and serializer. There is no JSON library.
- `src/shared/rdbms_tools.c`: the tool catalogue (JSON schemas, written as string literals) and the `tools/call` handlers. It calls the backend through the `db_*` API declared in `include/db_sqlite.h`.
- `src/shared/mcp_env.c`: environment readers used by the `main_*.c` files (`mcp_env_str`, `mcp_env_str_or`, `mcp_env_int`, `mcp_env_readonly`).
- JSON string escaping has one implementation, `json_escape_into` in `json_rpc.c`. Use `json_escape_string` for an allocated copy, or `sf_buf_json_escaped` to append to an `SfBuf`.

**Backend contract.** `rdbms_tools.c` calls SQLite-shaped `db_*` functions (`db_execute_read`, `db_execute_write`, `db_explain`, `db_describe_table`, `db_export_data`, `db_import_data`, `db_check_health`, `db_backup`, and others). Every backend implements the same symbols: SQLite in `src/sqlite/db_sqlite_core.c`, PostgreSQL in `src/postgres/db_postgres.c`, Snowflake in `src/snowflake/db_snowflake_core.c`, BigQuery in `src/bigquery/db_bigquery.c`, Athena in `src/athena/db_athena.c`. Each `main_*.c` does the same sequence:

1. Read environment variables into that backend's config struct.
2. Call its init function (`db_init`, `pg_db_init`, `sf_db_init`, `bq_db_init`, `athena_db_init`).
3. Call `tools_set_profile(...)` to set the server name, DB label, and whether `backup_database` is advertised.
4. Call `mcp_serve_stdio()`, then close.

To add a tool, change the schema and handler in `rdbms_tools.c`, then implement the new `db_*` function in every backend (or omit it from the backends that cannot support it, using the profile flags).

**The Glue server is the exception: it is not SQL-shaped.** `src/glue/glue_tools.c` implements the `tools_handle_*` entry points declared in `rdbms_tools.h` with its own tool catalogue, so `mcp_loop.c` is reused but `rdbms_tools.c` and the `db_*` contract are not linked. `src/glue/aws_json.c` is the generic SigV4 AWS JSON RPC client (with throttle retry) that Glue and Step Functions share. `main_glue.c` opens one client for each service, and each loads its own credentials lazily. `sfn_executions.c` and `sfn_history.c` implement the Step Functions tool, which links failed executions to Glue jobs by parsing the `cause` of `TaskFailed` history events. For `.sync` Glue tasks that cause is the Glue job run as JSON. `glue_logs.c` reads job run logs through a third client for CloudWatch Logs (`Logs_20140328`). Its first log group runs on the calling thread so the HTTP stack is initialised before the parallel fan-out. It loads credentials lazily on the first tool call. `glue_pool.c` is a small Win32/pthread parallel-for; `aws_json_call` is thread-safe, but `aws_json_refresh` must run on the main thread before a fan-out, and one sequential request must precede the fan-out so `sf_http.c` can initialise libcurl.

**Shared network and buffer code lives under `src/snowflake/`, not in `shared/`.** `sf_http.c` (HTTP client) and `sf_buf.c` (growable buffer) are compiled into the BigQuery, Athena, and PostgreSQL binaries too. Expect to find them there when you go looking. `sf_http.c` uses WinHTTP on Windows and libcurl elsewhere (`#ifdef _WIN32`).

**Authentication is per backend:**

- **Snowflake:** external-browser SSO. `sf_auth.c` runs the flow, `sf_browser.c` opens the browser, and `sf_loopback.c` catches the redirect on a local port. Sign-in happens on the first tool call, not at startup.
- **BigQuery:** Google desktop OAuth (`bq_oauth.c`). The refresh token is cached in the user's config directory.
- **Athena:** no AWS SDK or CLI. `aws_credentials.c` resolves credentials (env vars, then the shared profile file), `aws_sso.c` runs the IAM Identity Center device flow and reuses `~/.aws/sso/cache`, and `aws_sigv4.c` signs requests.
- **PostgreSQL:** wire protocol from scratch (`src/postgres/pg_scram.c`, `pg_md5.c`). No libpq.
- **SQLite:** the amalgamation `src/sqlite/sqlite3.c` is compiled in.

## Conventions and gotchas

- **stdout is the protocol channel.** Every log line must go to `stderr`. A stray `printf` corrupts the JSON-RPC stream.
- **Secrets are wiped after use.** Passwords and keys are zeroed with `mcp_wipe_memory()` once the backend has connected. Keep to this pattern for any new credential.
- **Identifiers are validated, values are bound.** Table and column names go through `db_validate_identifier` (every backend defines it) before being put into SQL. Values use parameter binding, not string concatenation.
- **`READONLY` mode is advisory in the server.** It disables `write_query` (and `import_data` where it applies). The README is explicit that the database role or IAM policy is the real enforcement.
- **Protocol versions:** `initialize` answers `2025-11-25`, `server/discover` answers `2026-07-28`. Both are supported; check `tools_handle_initialize` and `tools_handle_discover` before changing either.
- **Platform split:** Windows builds use WinHTTP and system libraries only. Linux builds need libcurl for Snowflake, BigQuery, and Athena.
- **Line budget:** the README and file headers ask for small source files (the headers name 150–450 lines per file). In practice files are kept under about 550 lines; when one grows past that, split it by topic (for example `sf_query.c` for running queries and `sf_fetch.c` for result partitions, chunks and pages, sharing helpers through `include/sf_query_internal.h`).
- **Postgres sources live only in `src/postgres/`.** The old root copies of `db_postgres.c`, `main_postgres.c`, `pg_md5.c`, `pg_scram.c` and `test_runner_postgres.c` were removed. Do not recreate them at the top of `src/`.
