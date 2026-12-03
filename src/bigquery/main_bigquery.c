/* BigQuery MCP server entry point. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "db_bigquery.h"
#include "rdbms_tools.h"
#include "mcp_loop.h"
#include "mcp_env.h"

int main(void) {
    mcp_configure_stdio();
    fprintf(stderr, "[INFO] Starting BigQuery MCP Server (GoogleSQL / OAuth 2.0)...\n");

    McpProfile profile = {
        "bigquery-mcp-server", "BigQuery",
        "Check BigQuery API connectivity, current project, user, and location", false, NULL
    };
    tools_set_profile(&profile);
    tools_set_errors_as_results(true);

    BqConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.host = mcp_env_str("BIGQUERY_HOST");
    cfg.project_id = mcp_env_str("BIGQUERY_PROJECT_ID");
    cfg.dataset = mcp_env_str("BIGQUERY_DATASET");
    cfg.location = mcp_env_str("BIGQUERY_LOCATION");
    cfg.oauth_client_id = mcp_env_str("BIGQUERY_OAUTH_CLIENT_ID");
    cfg.oauth_client_secret = mcp_env_str("BIGQUERY_OAUTH_CLIENT_SECRET");
    cfg.oauth_refresh_token = mcp_env_str("BIGQUERY_OAUTH_REFRESH_TOKEN");
    cfg.read_only = mcp_env_readonly("BIGQUERY_ACCESS_MODE");
    cfg.timeout_seconds = mcp_env_int("BIGQUERY_TIMEOUT_SECONDS", 60);

    char err[512];
    if (!bq_db_init(&cfg, err, sizeof(err))) {
        fprintf(stderr, "[FATAL] BigQuery configuration error: %s\n", err);
        return EXIT_FAILURE;
    }
    fprintf(stderr, "[INFO] BigQuery project %s (%s). User OAuth sign-in is performed on first use when no refresh token is cached.\n",
            cfg.project_id, cfg.read_only ? "READONLY" : "READWRITE");

    int rc = mcp_serve_stdio();
    bq_db_close();
    fprintf(stderr, "[INFO] BigQuery MCP Server stopped.\n");
    return rc;
}
