/*
 * glue_internal.h - Helpers shared between the Glue source files
 *
 * Line budget constraint: < 150 lines
 */

#ifndef GLUE_INTERNAL_H
#define GLUE_INTERNAL_H

#include <stddef.h>
#include "sf_buf.h"

#define GLUE_ERR_MAX 1500 /* bytes of ErrorMessage kept per run */

/* malloc'd copy of at most max bytes, never splitting a UTF-8 sequence. NULL for NULL input. */
char *glue_dup_trunc(const char *s, size_t max);

/* Append s as a JSON string, or null when s is NULL. */
void glue_put_str(SfBuf *b, const char *s);

/* Append epoch seconds as an ISO 8601 UTC string ("2026-12-17T15:16:23Z"), or null when t <= 0. */
void glue_put_time(SfBuf *b, double t);

#endif /* GLUE_INTERNAL_H */
