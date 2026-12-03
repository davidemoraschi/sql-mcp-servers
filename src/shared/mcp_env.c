/*
 * mcp_env.c - Environment variable readers shared by the server entry points
 *
 * Line budget constraint: < 150 lines
 */
#ifndef _CRT_SECURE_NO_WARNINGS
  #define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "mcp_env.h"

const char *mcp_env_str(const char *name) {
    const char *v = getenv(name);
    return (v && v[0]) ? v : NULL;
}

const char *mcp_env_str_or(const char *name, const char *fallback) {
    const char *v = mcp_env_str(name);
    return v ? v : fallback;
}

int mcp_env_int(const char *name, int fallback) {
    const char *v = mcp_env_str(name);
    return v ? atoi(v) : fallback;
}

bool mcp_env_readonly(const char *name) {
    const char *v = mcp_env_str(name);
    char upper[32];
    size_t i = 0;
    if (!v || strlen(v) >= sizeof(upper)) return false;
    for (; v[i]; i++) upper[i] = (char)toupper((unsigned char)v[i]);
    upper[i] = '\0';
    return strcmp(upper, "READONLY") == 0 || strcmp(upper, "READ_ONLY") == 0;
}
