/*
 * sfn_executions.c - Failed Step Functions executions with their Glue failures
 *
 * Phase 1 (sequential): ListStateMachines.
 * Phase 2 (parallel per machine): ListExecutions filtered to FAILED and TIMED_OUT, so only
 *   failures are paged, then one unfiltered call for the machine's latest execution.
 * Phase 3 (parallel per execution): GetExecutionHistory for the newest failures (sfn_history.c).
 *
 * Line budget constraint: < 450 lines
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
#include "sfn_executions.h"
#include "sfn_internal.h"
#include "glue_internal.h"
#include "glue_pool.h"

#define SFN_MACHINES_PAGE 1000
#define SFN_EXECUTIONS_PAGE 1000
#define SFN_MAX_PAGES 5
/* An execution can stop long after it started; read this far back before ignoring older starts. */
#define SFN_START_SLACK_S (7.0 * 24 * 3600)

typedef struct {
    char *arn, *name;
    int failed;                  /* FAILED + TIMED_OUT executions that stopped inside the window */
    double last_when;
    SfnExec *ex;                 /* newest failures, newest first (capacity = detail limit) */
    int nex;
    bool list_truncated;         /* hit SFN_MAX_PAGES while listing */
    char *latest_status;
    double latest_started;
    char *err;
} Machine;

typedef struct {
    Machine *v;
    size_t n, cap;
} MachineList;

typedef struct {
    const AwsJsonClient *client;
    MachineList *list;
    double cutoff;
    int detail_limit;
} ScanCtx;

static double num(const JsonValue *obj, const char *key) {
    return json_number_value(json_object_get(obj, key));
}

static const char *str(const JsonValue *obj, const char *key) {
    return json_string_value(json_object_get(obj, key));
}

static double exec_when(const SfnExec *e) {
    return e->stopped > 0 ? e->stopped : e->started;
}

static void free_machines(MachineList *l) {
    size_t i;
    int k;
    for (i = 0; i < l->n; i++) {
        Machine *m = &l->v[i];
        for (k = 0; k < m->nex; k++)
            sfn_exec_free(&m->ex[k]);
        free(m->ex);
        free(m->arn);
        free(m->name);
        free(m->latest_status);
        free(m->err);
    }
    free(l->v);
    memset(l, 0, sizeof(*l));
}

static bool machine_push(MachineList *l, const char *arn, const char *name, int detail_limit) {
    Machine *m;
    if (l->n == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 64;
        Machine *nv = (Machine *)realloc(l->v, nc * sizeof(Machine));
        if (!nv) return false;
        l->v = nv;
        l->cap = nc;
    }
    m = &l->v[l->n];
    memset(m, 0, sizeof(*m));
    m->arn = glue_dup_trunc(arn, 2048);
    m->name = glue_dup_trunc(name ? name : arn, 1024);
    m->ex = (SfnExec *)calloc((size_t)detail_limit, sizeof(SfnExec));
    l->n++; /* counted first so a partial entry is still freed by free_machines */
    return m->arn && m->name && m->ex;
}

/* Body for ListStateMachines / ListExecutions: optional ARN, optional status filter, page size, token. */
static char *list_body(const char *arn, const char *status, int page, const char *token) {
    SfBuf b = {0};
    sf_buf_str(&b, "{");
    if (arn) {
        sf_buf_str(&b, "\"stateMachineArn\":\"");
        sf_buf_json_escaped(&b, arn);
        sf_buf_str(&b, "\",");
    }
    if (status) {
        sf_buf_str(&b, "\"statusFilter\":\"");
        sf_buf_str(&b, status);
        sf_buf_str(&b, "\",");
    }
    sf_buf_printf(&b, "\"maxResults\":%d", page);
    if (token) {
        sf_buf_str(&b, ",\"nextToken\":\"");
        sf_buf_json_escaped(&b, token);
        sf_buf_str(&b, "\"");
    }
    sf_buf_str(&b, "}");
    return sf_buf_take(&b);
}

/* Phase 1. Sequential (NextToken chain); also initialises the HTTP stack before the fan-out. */
static bool list_machines(const AwsJsonClient *c, MachineList *out, int detail_limit, int *express, char *err,
                          size_t cap) {
    char *token = NULL;
    for (;;) {
        char *body = list_body(NULL, NULL, SFN_MACHINES_PAGE, token);
        JsonValue *root, *arr;
        const char *next;
        size_t i;
        free(token);
        token = NULL;
        if (!body) {
            snprintf(err, cap, "Out of memory");
            return false;
        }
        root = aws_json_call(c, "ListStateMachines", body, err, cap);
        free(body);
        if (!root) return false;
        arr = json_object_get(root, "stateMachines");
        for (i = 0; arr && arr->type == JSON_ARRAY && i < arr->u.array.count; i++) {
            const JsonValue *m = arr->u.array.items[i];
            const char *type = str(m, "type");
            if (type && !strcmp(type, "EXPRESS")) {
                (*express)++;
                continue;
            }
            if (!machine_push(out, str(m, "stateMachineArn"), str(m, "name"), detail_limit)) {
                snprintf(err, cap, "Out of memory");
                json_free(root);
                return false;
            }
        }
        next = str(root, "nextToken");
        token = (next && *next) ? glue_dup_trunc(next, 8192) : NULL;
        json_free(root);
        if (!token) return true;
    }
}

/* Keep the `k` most recently stopped failures; strings are copied only for those that are kept. */
static void keep_top(Machine *m, int k, const JsonValue *x) {
    SfnExec cand;
    double when;
    int pos;
    memset(&cand, 0, sizeof(cand));
    cand.started = num(x, "startDate");
    cand.stopped = num(x, "stopDate");
    when = exec_when(&cand);
    if (m->nex == k) {
        if (when <= exec_when(&m->ex[k - 1])) return;
        sfn_exec_free(&m->ex[k - 1]);
        m->nex--;
    }
    for (pos = m->nex; pos > 0 && exec_when(&m->ex[pos - 1]) < when; pos--)
        m->ex[pos] = m->ex[pos - 1];
    cand.arn = glue_dup_trunc(str(x, "executionArn"), 2048);
    cand.name = glue_dup_trunc(str(x, "name"), 512);
    cand.status = glue_dup_trunc(str(x, "status"), 32);
    m->ex[pos] = cand;
    m->nex++;
}

/* Page through the executions of one status; counts those that stopped inside the window. */
static bool scan_status(const ScanCtx *x, Machine *m, const char *status, char *err, size_t cap) {
    char *token = NULL;
    int pages = 0;
    for (;;) {
        char *body = list_body(m->arn, status, SFN_EXECUTIONS_PAGE, token);
        JsonValue *root, *arr;
        const char *next;
        double oldest = 1e300;
        size_t i;
        free(token);
        token = NULL;
        if (!body) {
            snprintf(err, cap, "Out of memory");
            return false;
        }
        root = aws_json_call(x->client, "ListExecutions", body, err, cap);
        free(body);
        if (!root) return false;
        arr = json_object_get(root, "executions");
        for (i = 0; arr && arr->type == JSON_ARRAY && i < arr->u.array.count; i++) {
            const JsonValue *ex = arr->u.array.items[i];
            double started = num(ex, "startDate"), stopped = num(ex, "stopDate");
            double when = stopped > 0 ? stopped : started;
            if (started > 0 && started < oldest) oldest = started;
            if (when < x->cutoff) continue;
            m->failed++;
            if (when > m->last_when) m->last_when = when;
            keep_top(m, x->detail_limit, ex);
        }
        next = str(root, "nextToken");
        token = (next && *next) ? glue_dup_trunc(next, 8192) : NULL;
        json_free(root);
        if (!token || oldest < x->cutoff - SFN_START_SLACK_S) break;
        if (++pages >= SFN_MAX_PAGES) {
            m->list_truncated = true;
            break;
        }
    }
    free(token);
    return true;
}

/* The machine's newest execution of any status, so a monitor can tell recovered from still failing. */
static void read_latest(const ScanCtx *x, Machine *m) {
    char err[256], *body = list_body(m->arn, NULL, 1, NULL);
    JsonValue *root;
    const JsonValue *arr;
    if (!body) return;
    root = aws_json_call(x->client, "ListExecutions", body, err, sizeof(err));
    free(body);
    if (!root) return; /* optional detail: not worth failing the machine */
    arr = json_object_get(root, "executions");
    if (arr && arr->type == JSON_ARRAY && arr->u.array.count > 0) {
        m->latest_status = glue_dup_trunc(str(arr->u.array.items[0], "status"), 32);
        m->latest_started = num(arr->u.array.items[0], "startDate");
    }
    json_free(root);
}

/* Phase 2 task. */
static void scan_machine(void *vctx, size_t i) {
    const ScanCtx *x = (const ScanCtx *)vctx;
    Machine *m = &x->list->v[i];
    char err[512] = "";
    if (!scan_status(x, m, "FAILED", err, sizeof(err)) || !scan_status(x, m, "TIMED_OUT", err, sizeof(err))) {
        m->err = glue_dup_trunc(err[0] ? err : "ListExecutions failed", 600);
        return;
    }
    if (m->failed > 0) read_latest(x, m);
}

typedef struct {
    const AwsJsonClient *client;
    SfnExec **all;
} HistCtx;

/* Phase 3 task. */
static void history_task(void *vctx, size_t i) {
    const HistCtx *h = (const HistCtx *)vctx;
    sfn_fetch_history(h->client, h->all[i]);
}

static int cmp_recent(const void *a, const void *b) {
    const Machine *x = *(const Machine *const *)a, *y = *(const Machine *const *)b;
    if (x->last_when != y->last_when) return x->last_when < y->last_when ? 1 : -1;
    return y->failed - x->failed;
}

static void emit_glue(SfBuf *b, const SfnGlueRef *g) {
    sf_buf_str(b, "{\"state\":");
    glue_put_str(b, g->state);
    sf_buf_str(b, ",\"job_name\":");
    glue_put_str(b, g->job_name);
    sf_buf_str(b, ",\"job_run_id\":");
    glue_put_str(b, g->run_id);
    sf_buf_str(b, ",\"job_run_state\":");
    glue_put_str(b, g->run_state);
    sf_buf_printf(b, ",\"attempt\":%d,\"error_message\":", g->attempt);
    glue_put_str(b, g->error_message);
    sf_buf_str(b, ",\"step_functions_error\":");
    glue_put_str(b, g->error_code);
    sf_buf_str(b, "}");
}

static void emit_exec(SfBuf *b, const SfnExec *e) {
    int i;
    sf_buf_str(b, "{\"execution_name\":");
    glue_put_str(b, e->name);
    sf_buf_str(b, ",\"execution_arn\":");
    glue_put_str(b, e->arn);
    sf_buf_str(b, ",\"status\":");
    glue_put_str(b, e->status);
    sf_buf_str(b, ",\"started_on\":");
    glue_put_time(b, e->started);
    sf_buf_str(b, ",\"stopped_on\":");
    glue_put_time(b, e->stopped);
    sf_buf_str(b, ",\"error\":");
    glue_put_str(b, e->error);
    sf_buf_str(b, ",\"cause\":");
    glue_put_str(b, e->cause);
    sf_buf_str(b, ",\"final_state\":");
    glue_put_str(b, e->final_state);
    sf_buf_str(b, ",\"glue_job_failures\":[");
    for (i = 0; i < e->nglue; i++) {
        if (i) sf_buf_str(b, ",");
        emit_glue(b, &e->glue[i]);
    }
    sf_buf_str(b, "]");
    if (e->history_err) {
        sf_buf_str(b, ",\"history_error\":");
        glue_put_str(b, e->history_err);
    }
    sf_buf_str(b, "}");
}

static void emit_machine(SfBuf *b, const Machine *m) {
    int i;
    sf_buf_str(b, "{\"state_machine\":");
    glue_put_str(b, m->name);
    sf_buf_str(b, ",\"state_machine_arn\":");
    glue_put_str(b, m->arn);
    sf_buf_printf(b, ",\"failed_executions\":%d,\"latest_execution\":{\"status\":", m->failed);
    glue_put_str(b, m->latest_status);
    sf_buf_str(b, ",\"started_on\":");
    glue_put_time(b, m->latest_started);
    sf_buf_str(b, "},\"executions\":[");
    for (i = 0; i < m->nex; i++) {
        if (i) sf_buf_str(b, ",");
        emit_exec(b, &m->ex[i]);
    }
    sf_buf_str(b, "]");
    if (m->failed > m->nex) sf_buf_printf(b, ",\"details_shown\":%d", m->nex);
    if (m->list_truncated) sf_buf_str(b, ",\"history_truncated\":true");
    /* One of the two status scans failed (see "errors"): more failures may exist than are counted here. */
    if (m->err) sf_buf_str(b, ",\"incomplete\":true");
    sf_buf_str(b, "}");
}

static char *render(const MachineList *l, int hours, double now, double cutoff, int express, size_t failing) {
    SfBuf b = {0};
    const Machine **order = (const Machine **)malloc((failing ? failing : 1) * sizeof(*order));
    size_t i, k = 0;
    bool first = true;
    if (!order) return NULL;
    for (i = 0; i < l->n; i++)
        if (l->v[i].failed > 0) order[k++] = &l->v[i];
    qsort(order, k, sizeof(*order), cmp_recent);
    sf_buf_printf(&b, "{\"window_hours\":%d,\"since\":", hours);
    glue_put_time(&b, cutoff);
    sf_buf_str(&b, ",\"generated_at\":");
    glue_put_time(&b, now);
    sf_buf_printf(&b, ",\"failure_statuses\":[\"FAILED\",\"TIMED_OUT\"],\"state_machines_scanned\":%d,"
                      "\"express_skipped\":%d,\"state_machines_with_failures\":%d,\"state_machines\":[",
                  (int)l->n, express, (int)failing);
    for (i = 0; i < k; i++) {
        if (i) sf_buf_str(&b, ",");
        emit_machine(&b, order[i]);
    }
    sf_buf_str(&b, "],\"errors\":[");
    for (i = 0; i < l->n; i++) {
        if (!l->v[i].err) continue;
        sf_buf_str(&b, first ? "{\"state_machine\":" : ",{\"state_machine\":");
        first = false;
        glue_put_str(&b, l->v[i].name);
        sf_buf_str(&b, ",\"error\":");
        glue_put_str(&b, l->v[i].err);
        sf_buf_str(&b, "}");
    }
    sf_buf_str(&b, "]}");
    free(order);
    return sf_buf_take(&b);
}

char *sfn_list_failed_executions(AwsJsonClient *client, int hours, int detail_limit, int concurrency, char *err,
                                 size_t cap) {
    MachineList list = {0};
    ScanCtx ctx;
    HistCtx hctx;
    SfnExec **all = NULL;
    double now;
    size_t i, total = 0, n = 0, failing = 0, errors = 0;
    int k, express = 0;
    char *out;

    if (hours < 1) hours = 24;
    if (hours > 2160) hours = 2160;
    if (detail_limit < 1) detail_limit = SFN_DEFAULT_DETAIL_LIMIT;
    if (detail_limit > SFN_MAX_DETAIL_LIMIT) detail_limit = SFN_MAX_DETAIL_LIMIT;
    if (!aws_json_refresh(client, err, cap)) return NULL;
    now = (double)time(NULL);
    if (!list_machines(client, &list, detail_limit, &express, err, cap)) {
        free_machines(&list);
        return NULL;
    }
    ctx.client = client;
    ctx.list = &list;
    ctx.cutoff = now - (double)hours * 3600.0;
    ctx.detail_limit = detail_limit;
    glue_parallel_for(list.n, concurrency, scan_machine, &ctx);

    for (i = 0; i < list.n; i++) {
        total += (size_t)list.v[i].nex;
        if (list.v[i].failed > 0) failing++;
        if (list.v[i].err) errors++;
    }
    if (list.n > 0 && errors == list.n) {
        snprintf(err, cap, "ListExecutions failed for all %d state machines; first error: %s", (int)list.n,
                 list.v[0].err);
        free_machines(&list);
        return NULL;
    }
    all = (SfnExec **)malloc((total ? total : 1) * sizeof(*all));
    if (!all) {
        snprintf(err, cap, "Out of memory");
        free_machines(&list);
        return NULL;
    }
    for (i = 0; i < list.n; i++)
        for (k = 0; k < list.v[i].nex; k++)
            all[n++] = &list.v[i].ex[k];
    hctx.client = client;
    hctx.all = all;
    glue_parallel_for(n, concurrency, history_task, &hctx);
    free(all);

    out = render(&list, hours, now, ctx.cutoff, express, failing);
    if (!out) snprintf(err, cap, "Out of memory");
    free_machines(&list);
    return out;
}
