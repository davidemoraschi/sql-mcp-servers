/*
 * mcp_env.h - Environment variable readers shared by the server entry points
 *
 * An unset variable and an empty one are treated the same.
 *
 * Line budget constraint: < 150 lines
 */

#ifndef MCP_ENV_H
#define MCP_ENV_H

#include <stdbool.h>

/* The variable's value, or NULL when it is unset or empty. Points into the
 * environment block (not a copy), so it may be wiped in place after use. */
const char *mcp_env_str(const char *name);

/* Like mcp_env_str, but returns fallback when the variable is unset or empty. */
const char *mcp_env_str_or(const char *name, const char *fallback);

/* The variable parsed with atoi, or fallback when it is unset or empty. */
int mcp_env_int(const char *name, int fallback);

/* True when the variable is READONLY or READ_ONLY, in any letter case. */
bool mcp_env_readonly(const char *name);

#endif /* MCP_ENV_H */
