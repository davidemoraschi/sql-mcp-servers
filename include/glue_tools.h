/*
 * glue_tools.h - MCP tool catalogue and handlers for the Glue server
 *
 * glue_tools.c implements the tools_handle_* entry points declared in
 * rdbms_tools.h, so the shared stdio loop (mcp_loop.c) is reused unchanged.
 *
 * Line budget constraint: < 150 lines
 */

#ifndef GLUE_TOOLS_H
#define GLUE_TOOLS_H

#include "aws_json.h"

/* Provide the Glue and Step Functions clients and the number of parallel requests.
 * Call before mcp_serve_stdio(). Each client loads its own credentials on first use. */
void glue_tools_configure(AwsJsonClient *glue, AwsJsonClient *sfn, int concurrency);

#endif /* GLUE_TOOLS_H */
