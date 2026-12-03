/*
 * sf_query_internal.h - helpers shared by sf_query.c (session, query execution)
 * and sf_fetch.c (partition, chunk and page fetching). Not part of the public
 * sf_query.h API.
 *
 * Line budget constraint: < 150 lines
 */

#ifndef SF_QUERY_INTERNAL_H
#define SF_QUERY_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include "sf_query.h"
#include "sf_http.h"

#define SF_REQ_TIMEOUT_MS 60000

/* Session state owned by sf_query.c. */
const char *sq_session_host(void);
bool sq_session_has_token(void);

/* Replace res->error_message with a formatted message and clear res->success. */
void sq_set_error(SfQueryResult *res, const char *fmt, ...);

/* One authenticated request to the session host. False (with res->error_message) on failure or non-2xx. */
bool sq_do_request(const char *method, const char *path, const char *body,
                   SfHttpResponse *http, SfQueryResult *res);

/* Parse rel="next" and rel="last" from a Link header value. */
void sq_parse_link(const char *link, char *next_url, size_t next_size, bool *is_last);

#endif /* SF_QUERY_INTERNAL_H */
