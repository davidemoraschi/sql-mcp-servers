/*
 * sf_fetch.c - Snowflake result continuation: v2 partitions, session-API
 * chunks and v1 Link-header pages of a query already run by sf_query.c.
 *
 * Line budget constraint: < 450 lines
 */
#ifndef _CRT_SECURE_NO_WARNINGS
  #define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "sf_query.h"
#include "sf_query_internal.h"
#include "sf_buf.h"
#include "sf_http.h"

SfQueryResult sf_session_fetch_partition(const char *statement_handle, int partition) {
    SfQueryResult res;
    SfHttpResponse http;
    char path[256];
    const char *p;
    memset(&res, 0, sizeof(res));
    memset(&http, 0, sizeof(http));
    if (!sq_session_has_token()) { sq_set_error(&res, "No active session"); return res; }
    /* Validate handle: alphanumeric, hyphens, underscores only */
    for (p = statement_handle; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_') {
            sq_set_error(&res, "Invalid statement handle"); return res;
        }
    }
    snprintf(path, sizeof(path), "/api/v2/statements/%s?partition=%d", statement_handle, partition);
    if (!sq_do_request("GET", path, NULL, &http, &res)) return res;
    res.root = json_parse(http.body);
    sf_http_free_response(&http);
    if (!res.root || res.root->type != JSON_OBJECT) {
        sq_set_error(&res, "Unreadable partition response"); return res;
    }
    /* Partition responses: {"data": [[row], [row], ...]} */
    res.rowset = json_object_get(res.root, "data");
    if (!res.rowset) {
        sq_set_error(&res, "No data in partition response"); return res;
    }
    res.success = true;
    return res;
}

SfQueryResult sf_session_fetch_chunk(const char *url, const JsonValue *chunk_headers) {
    SfQueryResult res;
    SfHttpResponse http;
    SfBuf headers = {NULL, 0, 0, false}, endpoint = {NULL, 0, 0, false}, body = {NULL, 0, 0, false};
    const char *end;
    memset(&res, 0, sizeof(res));
    memset(&http, 0, sizeof(http));
    if (!url || !*url) {
        sq_set_error(&res, "Invalid Snowflake result chunk URL"); return res;
    }
    if (url[0] == '/') {
        sf_buf_printf(&endpoint, "https://%s%s", sq_session_host(), url);
        url = endpoint.p;
    }
    if (!url || (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0)) {
        sf_buf_free(&endpoint);
        sq_set_error(&res, "Invalid Snowflake result chunk URL"); return res;
    }
    if (chunk_headers && chunk_headers->type == JSON_OBJECT) {
        for (size_t i = 0; i < chunk_headers->u.object.count; i++) {
            const char *name = chunk_headers->u.object.keys[i];
            const char *value = json_string_value(chunk_headers->u.object.values[i]);
            if (name && value) sf_buf_printf(&headers, "%s: %s\r\n", name, value);
        }
    }
    if (headers.oom || !sf_http_get_url(url, headers.p, true, SF_REQ_TIMEOUT_MS, &http)) {
        sq_set_error(&res, "Snowflake result chunk request failed: %s", http.error ? http.error : "transport error");
        sf_http_free_response(&http); sf_buf_free(&headers); sf_buf_free(&endpoint); return res;
    }
    sf_buf_free(&headers); sf_buf_free(&endpoint);
    if (http.status < 200 || http.status >= 300) {
        sq_set_error(&res, "Snowflake result chunk returned HTTP status %d", http.status);
        sf_http_free_response(&http); return res;
    }
    /* Session chunks are comma-separated row arrays, not a complete JSON array. */
    end = http.body ? http.body + strlen(http.body) : NULL;
    while (end && end > http.body && (isspace((unsigned char)end[-1]) || end[-1] == ',')) end--;
    sf_buf_str(&body, "[");
    if (end) sf_buf_add(&body, http.body, (size_t)(end - http.body));
    sf_buf_str(&body, "]");
    sf_http_free_response(&http);
    res.root = json_parse(body.p ? body.p : "[]");
    sf_buf_free(&body);
    if (!res.root || res.root->type != JSON_ARRAY) {
        sq_set_error(&res, "Unreadable Snowflake result chunk"); return res;
    }
    res.rowset = res.root;
    res.success = true;
    return res;
}

SfQueryResult sf_session_fetch_page(const char *path_and_query) {
    SfQueryResult res;
    SfHttpResponse http;
    memset(&res, 0, sizeof(res));
    memset(&http, 0, sizeof(http));
    if (!sq_session_has_token()) { sq_set_error(&res, "No active session"); return res; }
    if (!path_and_query || path_and_query[0] != '/') {
        sq_set_error(&res, "Invalid page URL"); return res;
    }
    if (!sq_do_request("GET", path_and_query, NULL, &http, &res)) return res;
    sq_parse_link(http.link_header,
                  res.next_page_url, sizeof(res.next_page_url),
                  &res.is_last_page);
    res.root = json_parse(http.body);
    sf_http_free_response(&http);
    if (!res.root || res.root->type != JSON_OBJECT) {
        sq_set_error(&res, "Unreadable page response"); return res;
    }
    /* v1 page response: same envelope as initial query */
    const JsonValue *data = json_object_get(res.root, "data");
    res.rowset = json_object_get(data, "rowset");
    if (!res.rowset && data && data->type == JSON_ARRAY) res.rowset = data;
    if (!res.rowset) { sq_set_error(&res, "No rowset in page response"); return res; }
    res.more_chunks = (res.next_page_url[0] != '\0');
    res.success = true;
    return res;
}
