# Optimization plan

Suggestions from the repo review, sorted from most to least impactful. Each item says what to change, why it matters, and how to check it. Items 1–9 are done and item 10 was skipped; each item's status line says what was done and what is still untested.

Impact ranking is judgment, not measurement. Build and test each change before merging.

---

## 1. Enable warnings everywhere and fix what they report

**Status: done.** Warning flags are on in `build.sh`, `build.bat` and CMake. The one warning found (C4130 in `src/bigquery/db_bigquery.c`) is fixed, and the MSVC Release build is clean.

**Impact: high.** Warnings catch bugs the code currently hides, such as unused variables, implicit conversions and missing returns.

- **Problem:** `Makefile` builds with `-Wall -Wextra`. `build.sh` and `CMakeLists.txt` do not. `build.bat` does not use `/W4`.
- **Change:** add `-Wall -Wextra` to `build.sh` and CMake. Add `/W4` to `build.bat`. Fix the warnings each build reports.
- **Check:** `make clean && make`, `./build.sh`, and a CMake build should all report the same warning set. The SQLite and PostgreSQL test runners must still pass.

## 2. One source of truth for the build file lists

**Status: done.** `CMakeLists.txt` is the only source list. `build.sh`, `build.bat` and `Makefile` are thin wrappers that run CMake and copy the binaries to `bin/` (or the repo root for `make`). The source lists match the old scripts binary for binary, and CI builds on Linux and Windows. Follow-ups: `build.bat` now fails if no executable is copied and also handles single-config generators, `.gitignore` covers the binaries `make` copies to the root, and the duplicated Windows Postgres test step was removed. The GCC warnings the first Linux build reported (misleading indentation, one format truncation in `aws_sso.c`) are fixed.

**Impact: high.** The same source lists are written out four times, in `build.sh`, `Makefile`, `CMakeLists.txt` and `build.bat`. They have already drifted: `build.bat` line 88 compiles the root `src\test_runner_postgres.c`, while the other scripts use `src/postgres/`.

- **Change:** keep CMake as the single source of truth and have the scripts call it, or generate the lists from one file. Remove the hand-maintained lists from the other three.
- **Check:** every binary produced by the old scripts is produced by the new build, with the same sources. Compare the object file lists before and after.

## 3. Remove the dead root copies of the Postgres backend

**Status: done.** The five root copies are deleted, and CLAUDE.md no longer mentions them. Nothing references the deleted paths except this plan.

**Impact: high.** CLAUDE.md warns that edits to the root copies have no effect. A future change may go into the wrong file.

- **Files:** `src/db_postgres.c` (differs from `src/postgres/db_postgres.c` by 57 changed lines), `src/main_postgres.c`, `src/pg_md5.c` and `src/pg_scram.c` (identical to the `src/postgres/` copies), and `src/test_runner_postgres.c`.
- **Change:** delete the four unused files. Remove the root test runner from `build.bat` line 88, which compiles it before the real one overwrites it.
- **Check:** `git grep` for each path after deletion. The Postgres build and test runner must still build.

## 4. Back off polling in the Athena query loop

**Status: done, not yet tested against a live account.** Athena (`wait_query` in `src/athena/db_athena.c`) and Snowflake (`sq_execute` in `src/snowflake/sf_query.c`) both start at 250 ms and double up to 5 s (`ATHENA_POLL_INITIAL_MS`/`ATHENA_POLL_MAX_MS`, `SF_POLL_INITIAL_MS`/`SF_POLL_MAX_MS`). Athena's timeout is now a clock deadline instead of a poll count. For a 60-second query this is about 17 `GetQueryExecution` calls instead of 120. A query that finishes just after a poll can return up to 5 s later than before. On timeout the Athena query is still not cancelled (`StopQueryExecution`); that is unchanged.

**Impact: medium.** Polling at a fixed interval adds latency to short queries and sends extra API calls on long ones, which can hit throttling limits.

- **Where:** `sleep_half()` and `wait_query()` in `src/athena/db_athena.c`.
- **Change:** start with a short interval and grow it (for example, double up to a cap). Apply the same idea to the Snowflake poll interval `SF_POLL_INTERVAL_MS` in `src/snowflake/sf_query.c`.
- **Check:** run a short and a long Athena query against the sandbox and count `GetQueryExecution` calls before and after.

## 5. Split the densely written Athena code

**Status: done (reformat only).** All nine files in `src/athena/` were reformatted with `clang-format` (4-space indent, 120 columns, string literals and comments untouched). With all whitespace removed, every file is identical to the original, so only layout changed. Long functions were not split; that is a refactor for a separate commit. Files over about 550 lines are now split by topic: `src/snowflake/sf_query.c` became `sf_query.c` (session and query execution) and `sf_fetch.c` (partitions, chunks and pages), sharing helpers through `include/sf_query_internal.h`.

**Impact: medium.** Some lines are over 1,000 characters. `src/athena/main_athena.c` puts its whole `main` on one line. `src/athena/aws_sso.c` and `src/athena/db_athena.c` pack several functions per line. This goes against the line budget in CLAUDE.md, makes code review hard and hides bugs.

- **Change:** reformat these files into one statement per line, and split long functions. No logic changes in the same commit.
- **Check:** diff the compiled binary's behaviour with the existing test runner. Reformatting alone should give an identical test result.

## 6. Move shared helpers into `src/shared/`

**Status: done, escaper not yet tested on control characters.** `src/shared/mcp_env.c` (`include/mcp_env.h`) provides `mcp_env_str`, `mcp_env_str_or`, `mcp_env_int` and `mcp_env_readonly`, used by the Athena, BigQuery, Postgres and Snowflake entry points. SQLite's `main.c` keeps raw `getenv`, because it treats an empty `SQLITE_BUSY_TIMEOUT_MS` as 0. Postgres and Snowflake now accept `READ_ONLY` as well as `READONLY`, like the other two. JSON escaping has one implementation, `json_escape_into` in `src/shared/json_rpc.c`, with `json_escape_string` for an allocated copy. `sf_buf_json_escaped` uses it too. This fixes a bug: the old `rdbms_tools.c` escaper left control characters other than `\n`, `\r` and `\t` unescaped, which produced invalid JSON.

**Impact: medium-low.** The same helpers exist in several places:

- Env readers: `env_int` and `iequals` in `src/snowflake/main_snowflake.c` and `src/postgres/main_postgres.c`. `env_value`, `env_int` and `env_readonly` in `src/bigquery/main_bigquery.c`. `envv` and `envi` in `src/athena/main_athena.c`.
- JSON escaping: `json_escape_string` in `src/shared/rdbms_tools.c`, `json_escape_value` in `src/sqlite/db_sqlite_transfer.c`, and `sf_buf_json_escaped` in `src/snowflake/sf_buf.c`.

- **Change:** add `src/shared/env.c` and reuse one JSON escaper.
- **Check:** all test runners pass. Test the escaper on quotes, backslashes, newlines and control characters.

## 7. Remove unused functions and declarations

**Status: done.** Removed `athena_catalog`, `athena_is_read_only` and `sf_format_result`, with their declarations.

**Impact: low-medium.** Unused code is harmless at runtime but confuses readers.

- **Candidates:** `athena_catalog` and `athena_is_read_only` (`include/athena_internal.h`, `src/athena/db_athena.c`), and `sf_format_result` (`src/snowflake/db_snowflake_core.c`, declared in `include/db_snowflake_internal.h`).
- **Correction:** `athena_database` was listed here too, but `src/athena/db_athena_schema.c` uses it, so it stays.
- **Check:** the build passes with no new warnings.

## 8. Remove committed Visual Studio artifacts

**Status: done.** `res/app.aps` and `res/postgres.aps` were removed from git with `git rm --cached` (local copies kept for the Visual Studio resource editor), and `*.aps` is now in `.gitignore`.

**Impact: low.** About 850 KB of Visual Studio cache files that no build uses.

- **Files:** `res/app.aps` and `res/postgres.aps` only.
- **Correction:** `res/app.ico` and `res/app.rc` must stay. They are Windows resource files: every per-server `.rc` includes `app.rc`, which embeds `app.ico` as the executable's icon.
- **Check:** `build.bat` and `CMakeLists.txt` still find all the `.rc` files they use.

## 9. Tidy `.gitignore`

**Status: done.** The UTF-16 filename line was removed, so `.gitignore` is plain ASCII text with LF endings and git diffs it as text. The `/call.cmd` and `/call.out` entries were removed. `/SnowflakeMCP.cpp` stays, because that file still exists in the repo root; delete the file first, then the line.

**Impact: low.** Remove the stray line that looks like a pasted filename, and the leftover entries for `/SnowflakeMCP.cpp`, `/call.cmd` and `/call.out`.

- **Check:** `git status` shows no new untracked files after the change.

## 10. Note the vendored SQLite version

**Status: skipped.** Decided not to do this. The vendored amalgamation is SQLite 3.54.1 (`SQLITE_VERSION` in `include/sqlite3.h`).

**Impact: low.** `src/sqlite/sqlite3.c` (9.8 MB) and `include/sqlite3.h` (710 KB) are vendored into git without a version note.

- **Change:** add a short note (version and source URL) to the README. Keep the vendored copy for the zero-dependency build.
- **Check:** the SQLite test runner passes with the same amalgamation.
