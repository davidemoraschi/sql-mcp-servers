/*
 * sfn_history.c - Failure details of one Step Functions execution
 *
 * A Glue task started with ".sync" fails with a Cause that is the Glue job run
 * record as JSON (JobName, Id, JobRunState, ErrorMessage, ...), so the failing Glue
 * job and its error can be read from the Step Functions history alone.
 *
 * Line budget constraint: < 250 lines
 */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sfn_internal.h"
#include "glue_internal.h"

#define SFN_HISTORY_EVENTS 200 /* newest events read per execution                 */
#define SFN_CAUSE_MAX 500
#define SFN_STR_MAX 512
#define SFN_MAX_HOPS 64

typedef struct {
    const char *type;
    const char *details_key;
} EventKind;

static const EventKind TERMINAL[] = {
    {"ExecutionFailed", "executionFailedEventDetails"},
    {"ExecutionTimedOut", "executionTimedOutEventDetails"},
    {"ExecutionAborted", "executionAbortedEventDetails"},
};
static const EventKind TASK[] = {
    {"TaskFailed", "taskFailedEventDetails"},
    {"TaskTimedOut", "taskTimedOutEventDetails"},
};

static double num(const JsonValue *obj, const char *key) {
    return json_number_value(json_object_get(obj, key));
}

static const char *str(const JsonValue *obj, const char *key) {
    return json_string_value(json_object_get(obj, key));
}

static char *dup_str(const char *s, size_t max) {
    return glue_dup_trunc(s, max);
}

void sfn_exec_free(SfnExec *e) {
    int i;
    if (!e) return;
    for (i = 0; i < e->nglue; i++) {
        SfnGlueRef *g = &e->glue[i];
        free(g->state);
        free(g->resource);
        free(g->error_code);
        free(g->job_name);
        free(g->run_id);
        free(g->run_state);
        free(g->error_message);
    }
    free(e->arn);
    free(e->name);
    free(e->status);
    free(e->error);
    free(e->cause);
    free(e->final_state);
    free(e->history_err);
    memset(e, 0, sizeof(*e));
}

static const JsonValue *find_event(const JsonValue *events, double id) {
    size_t i;
    if (id <= 0) return NULL;
    for (i = 0; i < events->u.array.count; i++)
        if (num(events->u.array.items[i], "id") == id) return events->u.array.items[i];
    return NULL;
}

/* Name of the state an event belongs to: follow previousEventId back to the *StateEntered event. */
static char *state_of(const JsonValue *events, const JsonValue *ev) {
    int hops;
    for (hops = 0; ev && hops < SFN_MAX_HOPS; hops++) {
        const JsonValue *d = json_object_get(ev, "stateEnteredEventDetails");
        if (d) return dup_str(str(d, "name"), SFN_STR_MAX);
        ev = find_event(events, num(ev, "previousEventId"));
    }
    return NULL;
}

/* Parse a cause string; returns the object only when it is a JSON object. */
static JsonValue *parse_object(const char *s) {
    JsonValue *v = s ? json_parse(s) : NULL;
    if (v && v->type != JSON_OBJECT) {
        json_free(v);
        return NULL;
    }
    return v;
}

static void set_terminal(SfnExec *e, const JsonValue *det) {
    const char *cause = str(det, "cause");
    JsonValue *c = parse_object(cause);
    e->error = dup_str(str(det, "error"), SFN_STR_MAX);
    /* A Glue run record as cause is reported through glue[] instead of being repeated here. */
    if (cause && !(c && json_object_get(c, "JobName"))) e->cause = dup_str(cause, SFN_CAUSE_MAX);
    json_free(c);
}

static void add_glue_ref(SfnExec *e, const JsonValue *events, const JsonValue *ev, const JsonValue *det) {
    SfnGlueRef *g;
    const char *cause = str(det, "cause");
    JsonValue *c;
    if (e->nglue >= SFN_MAX_GLUE_REFS) return;
    g = &e->glue[e->nglue++];
    c = parse_object(cause);
    g->state = state_of(events, ev);
    g->resource = dup_str(str(det, "resource"), SFN_STR_MAX);
    g->error_code = dup_str(str(det, "error"), SFN_STR_MAX);
    if (c && json_object_get(c, "JobName")) {
        g->job_name = dup_str(str(c, "JobName"), SFN_STR_MAX);
        g->run_id = dup_str(str(c, "Id"), SFN_STR_MAX);
        g->run_state = dup_str(str(c, "JobRunState"), 64);
        g->error_message = dup_str(str(c, "ErrorMessage"), GLUE_ERR_MAX);
        g->attempt = (int)num(c, "Attempt");
    } else {
        g->error_message = dup_str(cause, GLUE_ERR_MAX); /* not a run record: keep the raw text */
    }
    json_free(c);
}

static const EventKind *match(const EventKind *kinds, size_t n, const char *type) {
    size_t i;
    for (i = 0; i < n; i++)
        if (!strcmp(kinds[i].type, type)) return &kinds[i];
    return NULL;
}

void sfn_fetch_history(const AwsJsonClient *c, SfnExec *e) {
    SfBuf b = {0};
    char err[512] = "", *body;
    JsonValue *root;
    const JsonValue *events;
    bool have_terminal = false;
    size_t i;

    sf_buf_str(&b, "{\"executionArn\":\"");
    sf_buf_json_escaped(&b, e->arn);
    sf_buf_printf(&b, "\",\"reverseOrder\":true,\"includeExecutionData\":false,\"maxResults\":%d}",
                  SFN_HISTORY_EVENTS);
    body = sf_buf_take(&b);
    if (!body) {
        e->history_err = dup_str("Out of memory", 64);
        return;
    }
    root = aws_json_call(c, "GetExecutionHistory", body, err, sizeof(err));
    free(body);
    if (!root) {
        e->history_err = dup_str(err[0] ? err : "GetExecutionHistory failed", 600);
        return;
    }
    events = json_object_get(root, "events");
    for (i = 0; events && events->type == JSON_ARRAY && i < events->u.array.count; i++) {
        const JsonValue *ev = events->u.array.items[i];
        const char *type = str(ev, "type");
        const EventKind *k;
        if (!type) continue;
        k = !have_terminal ? match(TERMINAL, sizeof(TERMINAL) / sizeof(TERMINAL[0]), type) : NULL;
        if (k) {
            have_terminal = true;
            set_terminal(e, json_object_get(ev, k->details_key));
            e->final_state = state_of(events, ev);
            continue;
        }
        k = match(TASK, sizeof(TASK) / sizeof(TASK[0]), type);
        if (k) {
            const JsonValue *det = json_object_get(ev, k->details_key);
            const char *rtype = str(det, "resourceType");
            if (rtype && strstr(rtype, "glue")) add_glue_ref(e, events, ev, det);
        }
    }
    json_free(root);
}
