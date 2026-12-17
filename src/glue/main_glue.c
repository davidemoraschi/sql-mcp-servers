/*
 * main_glue.c - AWS Glue (and later Step Functions) MCP server entry point
 *
 * Credentials are resolved on the first tool call, not at startup, so the MCP
 * handshake is instant even when an SSO login is pending.
 *
 * Line budget constraint: < 150 lines
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "aws_json.h"
#include "glue_pool.h"
#include "glue_tools.h"
#include "mcp_env.h"
#include "mcp_loop.h"

#define GLUE_CONTENT_TYPE "application/x-amz-json-1.1"
#define GLUE_DEFAULT_CONCURRENCY 8

/* Copy of s without surrounding whitespace (cmd.exe's `set A=b && ...` keeps the space before &&). NULL if empty. */
static const char *trimmed(const char *s, char *buf, size_t cap) {
    size_t n;
    if (!s) return NULL;
    while (isspace((unsigned char)*s))
        s++;
    n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        n--;
    if (n == 0 || n >= cap) return NULL;
    memcpy(buf, s, n);
    buf[n] = '\0';
    return buf;
}

int main(void) {
    AwsJsonClient client;
    char err[1024], region_buf[64], profile_buf[256];
    const char *region, *profile;
    int timeout_s, concurrency, rc;

    mcp_configure_stdio();
    fprintf(stderr, "[INFO] Starting AWS Glue MCP Server (SigV4 / AWS JSON API)...\n");
    region = trimmed(mcp_env_str("AWS_REGION"), region_buf, sizeof(region_buf));
    if (!region) region = trimmed(mcp_env_str("AWS_DEFAULT_REGION"), region_buf, sizeof(region_buf));
    profile = trimmed(mcp_env_str("AWS_PROFILE"), profile_buf, sizeof(profile_buf));
    timeout_s = mcp_env_int("GLUE_TIMEOUT_SECONDS", 30);
    concurrency = mcp_env_int("GLUE_CONCURRENCY", GLUE_DEFAULT_CONCURRENCY);
    if (concurrency < 1) concurrency = 1;
    if (concurrency > GLUE_POOL_MAX_WORKERS) concurrency = GLUE_POOL_MAX_WORKERS;

    err[0] = '\0';
    if (!aws_json_open(&client, "glue", "AWSGlue", GLUE_CONTENT_TYPE, region, profile,
                       (timeout_s > 0 ? timeout_s : 30) * 1000, err, sizeof(err))) {
        fprintf(stderr, "[FATAL] Glue configuration error: %s\n", err);
        return EXIT_FAILURE;
    }
    glue_tools_configure(&client, concurrency);
    fprintf(stderr, "[INFO] Glue region %s, profile %s, %d parallel requests.\n", client.region,
            profile ? profile : "(default)", concurrency);
    rc = mcp_serve_stdio();
    aws_json_close(&client);
    fprintf(stderr, "[INFO] AWS Glue MCP Server stopped.\n");
    return rc;
}
