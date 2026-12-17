/*
 * glue_runs.c - Run history of one Glue job
 *
 * GetJobRuns returns runs newest first, so paging stops as soon as a page
 * contains a run that started before the window.
 *
 * Line budget constraint: < 250 lines
 */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "glue_jobs.h"
#include "glue_internal.h"

#define GLUE_RUNS_PAGE 200 /* GetJobRuns maximum page size */
#define STATE_SLOTS 16

typedef struct {
    char name[24];
    int n;
} StateCount;

static void tally(StateCount *t, int *used, const char *state) {
    int i;
    if (!state) state = "UNKNOWN";
    for (i = 0; i < *used; i++) {
        if (!strcmp(t[i].name, state)) {
            t[i].n++;
            return;
        }
    }
    if (*used < STATE_SLOTS) {
        snprintf(t[*used].name, sizeof(t[*used].name), "%s", state);
        t[*used].n = 1;
        (*used)++;
    }
}

static double num(const JsonValue *obj, const char *key) {
    return json_number_value(json_object_get(obj, key));
}

static char *runs_body(const char *job_name, int page, const char *token) {
    SfBuf b = {0};
    sf_buf_str(&b, "{\"JobName\":\"");
    sf_buf_json_escaped(&b, job_name);
    sf_buf_printf(&b, "\",\"MaxResults\":%d", page);
    if (token) {
        sf_buf_str(&b, ",\"NextToken\":\"");
        sf_buf_json_escaped(&b, token);
        sf_buf_str(&b, "\"");
    }
    sf_buf_str(&b, "}");
    return sf_buf_take(&b);
}

static void emit_run(SfBuf *b, const JsonValue *r, bool first) {
    char *msg = glue_dup_trunc(json_string_value(json_object_get(r, "ErrorMessage")), GLUE_ERR_MAX);
    sf_buf_str(b, first ? "{\"run_id\":" : ",{\"run_id\":");
    glue_put_str(b, json_string_value(json_object_get(r, "Id")));
    sf_buf_str(b, ",\"state\":");
    glue_put_str(b, json_string_value(json_object_get(r, "JobRunState")));
    sf_buf_printf(b, ",\"attempt\":%d,\"started_on\":", (int)num(r, "Attempt"));
    glue_put_time(b, num(r, "StartedOn"));
    sf_buf_str(b, ",\"completed_on\":");
    glue_put_time(b, num(r, "CompletedOn"));
    sf_buf_printf(b, ",\"execution_seconds\":%.0f,\"error_message\":", num(r, "ExecutionTime"));
    glue_put_str(b, msg);
    sf_buf_str(b, "}");
    free(msg);
}

char *glue_get_job_runs(AwsJsonClient *client, const char *job_name, int hours, int max_runs, char *err, size_t cap) {
    SfBuf runs = {0}, out = {0};
    StateCount counts[STATE_SLOTS];
    int used = 0, returned = 0, i;
    bool may_have_more = false, done = false;
    char *token = NULL;
    double now, cutoff;

    if (!job_name || !*job_name) {
        snprintf(err, cap, "job_name is required");
        return NULL;
    }
    if (hours < 1) hours = GLUE_DEFAULT_WINDOW_HOURS;
    if (hours > GLUE_MAX_WINDOW_HOURS) hours = GLUE_MAX_WINDOW_HOURS;
    if (max_runs < 1) max_runs = GLUE_DEFAULT_MAX_RUNS;
    if (max_runs > GLUE_MAX_MAX_RUNS) max_runs = GLUE_MAX_MAX_RUNS;
    if (!aws_json_refresh(client, err, cap)) return NULL;
    now = (double)time(NULL);
    cutoff = now - (double)hours * 3600.0;

    while (!done) {
        int want = max_runs - returned;
        char *body = runs_body(job_name, want > GLUE_RUNS_PAGE ? GLUE_RUNS_PAGE : want, token);
        JsonValue *root, *arr;
        const char *next;
        bool old_seen = false;
        size_t k;
        free(token);
        token = NULL;
        if (!body) {
            snprintf(err, cap, "Out of memory");
            sf_buf_free(&runs);
            return NULL;
        }
        root = aws_json_call(client, "GetJobRuns", body, err, cap);
        free(body);
        if (!root) {
            sf_buf_free(&runs);
            return NULL;
        }
        arr = json_object_get(root, "JobRuns");
        for (k = 0; arr && arr->type == JSON_ARRAY && k < arr->u.array.count; k++) {
            const JsonValue *r = arr->u.array.items[k];
            double started = num(r, "StartedOn");
            if (started > 0 && started < cutoff) {
                old_seen = true;
                continue;
            }
            emit_run(&runs, r, returned == 0);
            tally(counts, &used, json_string_value(json_object_get(r, "JobRunState")));
            returned++;
        }
        next = json_string_value(json_object_get(root, "NextToken"));
        token = (next && *next) ? glue_dup_trunc(next, 8192) : NULL;
        json_free(root);
        if (old_seen || !token) {
            done = true;
        } else if (returned >= max_runs) {
            may_have_more = true; /* more runs exist and some may still be inside the window */
            done = true;
        }
    }
    free(token);

    sf_buf_str(&out, "{\"job_name\":");
    glue_put_str(&out, job_name);
    sf_buf_printf(&out, ",\"window_hours\":%d,\"since\":", hours);
    glue_put_time(&out, cutoff);
    sf_buf_printf(&out, ",\"runs_returned\":%d,\"may_have_more\":%s,\"state_counts\":{", returned,
                  may_have_more ? "true" : "false");
    for (i = 0; i < used; i++) {
        if (i) sf_buf_str(&out, ",");
        sf_buf_str(&out, "\"");
        sf_buf_json_escaped(&out, counts[i].name);
        sf_buf_printf(&out, "\":%d", counts[i].n);
    }
    sf_buf_str(&out, "},\"runs\":[");
    sf_buf_str(&out, runs.p ? runs.p : "");
    sf_buf_str(&out, "]}");
    if (runs.oom || out.oom) {
        snprintf(err, cap, "Out of memory");
        sf_buf_free(&runs);
        sf_buf_free(&out);
        return NULL;
    }
    sf_buf_free(&runs);
    return sf_buf_take(&out);
}
