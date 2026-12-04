#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "db_athena.h"
#include "rdbms_tools.h"
#include "mcp_loop.h"
#include "mcp_env.h"
int main(void) {
    mcp_configure_stdio();
    fprintf(stderr, "[INFO] Starting AWS Athena MCP Server (SigV4 / AWS JSON API)...\n");
    McpProfile p = {"athena-mcp-server", "AWS Athena",
                    "Check Athena API connectivity, catalog, database, workgroup, and region", false,
                    "Describe an Athena table: for every column returns ordinal, column_name, column_type, most_frequent_value, min_value, max_value, null_percentage, unique_count, num_values, is_unique and median_value (numeric columns only). Accepts table, database.table or catalog.database.table; scans the table once per column, so it can take a while on large tables."};
    tools_set_profile(&p);
    tools_set_errors_as_results(true);
    AthenaConfig c;
    memset(&c, 0, sizeof(c));
    c.region = mcp_env_str("ATHENA_REGION");
    if (!c.region) c.region = mcp_env_str("AWS_REGION");
    if (!c.region) c.region = mcp_env_str("AWS_DEFAULT_REGION");
    c.database = mcp_env_str("ATHENA_DATABASE");
    c.catalog = mcp_env_str("ATHENA_CATALOG");
    c.workgroup = mcp_env_str("ATHENA_WORKGROUP");
    c.output_location = mcp_env_str("ATHENA_OUTPUT_LOCATION");
    c.profile = mcp_env_str("AWS_PROFILE");
    c.read_only = mcp_env_readonly("ATHENA_ACCESS_MODE");
    c.timeout_seconds = mcp_env_int("ATHENA_TIMEOUT_SECONDS", 300);
    char err[1024];
    if (!athena_db_init(&c, err, sizeof(err))) {
        fprintf(stderr, "[FATAL] Athena configuration error: %s\n", err);
        return EXIT_FAILURE;
    }
    fprintf(stderr, "[INFO] Athena region %s, catalog %s, database %s, workgroup %s (%s).\n", c.region,
            c.catalog ? c.catalog : "AwsDataCatalog", c.database ? c.database : "default",
            c.workgroup ? c.workgroup : "primary", c.read_only ? "READONLY" : "READWRITE");
    int rc = mcp_serve_stdio();
    athena_db_close();
    fprintf(stderr, "[INFO] AWS Athena MCP Server stopped.\n");
    return rc;
}
