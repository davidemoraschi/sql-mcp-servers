/*
 * rdbms_tools.h - Portable RDBMS MCP Tool Headers
 *
 * Line budget constraint: < 150 lines
 */

#ifndef RDBMS_TOOLS_H
#define RDBMS_TOOLS_H

#include "json_rpc.h"

/* Backend-specific wording and capabilities. Defaults to the SQLite profile. */
typedef struct {
    const char *server_name;   /* serverInfo.name                     */
    const char *db_label;      /* e.g. "SQLite", "Snowflake"          */
    const char *health_desc;   /* check_database_health description   */
    bool has_backup;           /* advertise/accept backup_database    */
    const char *describe_desc; /* describe_table description; NULL = default wording */
} McpProfile;

void tools_set_profile(const McpProfile *profile);

/* When enabled, a failed tools/call returns a normal result with isError=true
 * and the full backend message in content[] (MCP tool execution error), instead
 * of a JSON-RPC error whose message is generic. Off by default. */
void tools_set_errors_as_results(bool enable);

void tools_handle_initialize(const char *id);
void tools_handle_discover(const char *id);
void tools_handle_list(const char *id);
void tools_handle_call(const char *id, const JsonValue *params);

#endif /* RDBMS_TOOLS_H */
