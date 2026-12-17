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

typedef struct {
    AwsJsonClient *glue;  /* AWS Glue                                      */
    AwsJsonClient *sfn;   /* AWS Step Functions                            */
    AwsJsonClient *logs;  /* CloudWatch Logs (Glue job run logs)           */
    int concurrency;      /* parallel requests for fan-out operations      */
} GlueToolsConfig;

/* Provide the service clients. Call before mcp_serve_stdio(). The clients must outlive the
 * server loop; each loads its own credentials on first use. */
void glue_tools_configure(const GlueToolsConfig *config);

#endif /* GLUE_TOOLS_H */
