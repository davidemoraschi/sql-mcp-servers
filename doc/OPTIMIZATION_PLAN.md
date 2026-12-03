# Optimization plan

Suggestions from the repo review, sorted from most to least impactful. Nothing here has been applied yet. Each item says what to change, why it matters, and how to check it.

Impact ranking is judgment, not measurement. Build and test each change before merging.

---

## 1. Enable warnings everywhere and fix what they report

**Status: done.** Warning flags are on in `build.sh`, `build.bat` and CMake. The one warning found (C4130 in `src/bigquery/db_bigquery.c`) is fixed, and the MSVC Release build is clean.

**Impact: high.** Warnings catch bugs the code currently hides, such as unused variables, implicit conversions and missing returns.

- **Problem:** `Makefile` builds with `-Wall -Wextra`. `build.sh` and `CMakeLists.txt` do not. `build.bat` does not use `/W4`.
- **Change:** add `-Wall -Wextra` to `build.sh` and CMake. Add `/W4` to `build.bat`. Fix the warnings each build reports.
- **Check:** `make clean && make`, `./build.sh`, and a CMake build should all report the same warning set. The SQLite and PostgreSQL test runners must still pass.

## 2. One source of truth for the build file lists

**Status: done, not yet built.** `CMakeLists.txt` is the only source list. `build.sh`, `build.bat` and `Makefile` are thin wrappers that run CMake and copy the binaries to `bin/` (or the repo root for `make`). Verify with a clean build on each platform, and check that CI still finds `bin/`.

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

**Impact: medium.** Polling at a fixed interval adds latency to short queries and sends extra API calls on long ones, which can hit throttling limits.

- **Where:** `sleep_half()` and `wait_query()` in `src/athena/db_athena.c`.
- **Change:** start with a short interval and grow it (for example, double up to a cap). Apply the same idea to the Snowflake poll interval `SF_POLL_INTERVAL_MS` in `src/snowflake/sf_query.c`.
- **Check:** run a short and a long Athena query against the sandbox and count `GetQueryExecution` calls before and after.

## 5. Split the densely written Athena code

**Impact: medium.** Some lines are over 1,000 characters. `src/athena/main_athena.c` puts its whole `main` on one line. `src/athena/aws_sso.c` and `src/athena/db_athena.c` pack several functions per line. This goes against the line budget in CLAUDE.md, makes code review hard and hides bugs.

- **Change:** reformat these files into one statement per line, and split long functions. No logic changes in the same commit.
- **Check:** diff the compiled binary's behaviour with the existing test runner. Reformatting alone should give an identical test result.

## 6. Move shared helpers into `src/shared/`

**Impact: medium-low.** The same helpers exist in several places:

- Env readers: `env_int` and `iequals` in `src/snowflake/main_snowflake.c` and `src/postgres/main_postgres.c`. `env_value`, `env_int` and `env_readonly` in `src/bigquery/main_bigquery.c`. `envv` and `envi` in `src/athena/main_athena.c`.
- JSON escaping: `json_escape_string` in `src/shared/rdbms_tools.c`, `json_escape_value` in `src/sqlite/db_sqlite_transfer.c`, and `sf_buf_json_escaped` in `src/snowflake/sf_buf.c`.

- **Change:** add `src/shared/env.c` and reuse one JSON escaper.
- **Check:** all test runners pass. Test the escaper on quotes, backslashes, newlines and control characters.

## 7. Remove unused functions and declarations

**Impact: low-medium.** Unused code is harmless at runtime but confuses readers.

- **Candidates:** `athena_database`, `athena_catalog` and `athena_is_read_only` (`include/athena_internal.h`, `src/athena/db_athena.c` line 31), and `sf_format_result` (`src/snowflake/db_snowflake_core.c` line 154, declared in `include/db_snowflake_internal.h`).
- **Caveat:** these were found by a text search, not a compiler. Confirm with `-Wunused-function` before deleting.
- **Check:** the build passes with no new warnings.

## 8. Remove committed Visual Studio artifacts

**Impact: low.** About 1 MB of binaries that no build uses.

- **Files:** `res/app.aps`, `res/postgres.aps`, `res/app.ico`. Check `res/app.rc` too: no build script references it.
- **Change:** delete them with `git rm`. Keep the `.rc` files that the build scripts do reference.
- **Check:** `build.bat` and `CMakeLists.txt` still find all the `.rc` files they use.

## 9. Tidy `.gitignore`

**Impact: low.** Remove the stray line that looks like a pasted filename, and the leftover entries for `/SnowflakeMCP.cpp`, `/call.cmd` and `/call.out`.

- **Check:** `git status` shows no new untracked files after the change.

## 10. Note the vendored SQLite version

**Impact: low.** `src/sqlite/sqlite3.c` (9.8 MB) and `include/sqlite3.h` (710 KB) are vendored into git without a version note.

- **Change:** add a short note (version and source URL) to the README. Keep the vendored copy for the zero-dependency build.
- **Check:** the SQLite test runner passes with the same amalgamation.
