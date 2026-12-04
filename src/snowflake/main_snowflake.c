/*
 * main_snowflake.c - Native ANSI C / C11 Snowflake MCP Server
 *
 * Reuses the MCP loop and tool layer of the SQLite server; only the
 * backend (db_snowflake.c) and this configuration entry point differ.
 * Authentication is Snowflake external-browser SSO, run on the first query.
 *
 * Line budget constraint: < 350 lines
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

#include "db_snowflake.h"
#include "rdbms_tools.h"
#include "mcp_loop.h"
#include "mcp_env.h"

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    mcp_configure_stdio();

    fprintf(stderr, "[INFO] Starting Snowflake MCP Server (Dual-Era 2024-11-05 / 2026-07-28 / JSON-RPC 2.0)...\n");

    McpProfile profile;
    profile.server_name = "snowflake-mcp-server";
    profile.db_label = "Snowflake";
    profile.health_desc = "Check Snowflake connectivity and report the current account, region, user, role, warehouse, database, schema and version";
    profile.has_backup = false;
    profile.describe_desc = "Describe a Snowflake table: for every column returns ordinal, column_name, column_type, most_frequent_value, min_value, max_value, null_percentage, unique_count, num_values, is_unique and median_value (numeric columns only). Accepts TABLE, SCHEMA.TABLE or DATABASE.SCHEMA.TABLE; scans the table, so it can take a while on large tables.";
    tools_set_profile(&profile);
    tools_set_errors_as_results(true);

    SfSessionConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.account = mcp_env_str("SNOWFLAKE_ACCOUNT");
    cfg.user = mcp_env_str("SNOWFLAKE_USER");
    cfg.role = mcp_env_str("SNOWFLAKE_ROLE");
    cfg.warehouse = mcp_env_str("SNOWFLAKE_WAREHOUSE");
    cfg.database = mcp_env_str("SNOWFLAKE_DATABASE");
    cfg.schema = mcp_env_str("SNOWFLAKE_SCHEMA");
    cfg.callback_port = (unsigned short)mcp_env_int("SNOWFLAKE_CALLBACK_PORT", 0);
    cfg.sso_timeout_seconds = mcp_env_int("SNOWFLAKE_SSO_TIMEOUT_SECONDS", 120);
    cfg.query_timeout_seconds = mcp_env_int("SNOWFLAKE_QUERY_TIMEOUT_SECONDS", 300);

    bool read_only = mcp_env_readonly("SNOWFLAKE_ACCESS_MODE");

    char err[256];
    if (!sf_db_init(&cfg, read_only, err, sizeof(err))) {
        fprintf(stderr, "[FATAL] Snowflake configuration error: %s\n", err);
        return EXIT_FAILURE;
    }

    fprintf(stderr, "[INFO] Snowflake account %s, user %s (%s). Browser sign-in happens on the first query.\n",
            cfg.account, cfg.user, read_only ? "READONLY" : "READWRITE");

    int rc = mcp_serve_stdio();

    sf_db_close();
    fprintf(stderr, "[INFO] Snowflake MCP Server stopped.\n");
    return rc;
}
