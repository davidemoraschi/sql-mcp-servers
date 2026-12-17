/*
 * glue_jobs.c - Failed Glue job detection
 *
 * Strategy: list every job (GetJobs, sequential pages), then read each job's
 * runs (GetJobRuns, newest first) in parallel. A job's paging stops as soon as
 * the runs are older than the window plus that job's own timeout, because a run
 * cannot finish later than start + timeout. Frequent jobs therefore need one or
 * two pages and quiet jobs need one.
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
#include "glue_jobs.h"
#include "glue_pool.h"
#include "glue_internal.h"
#include "sf_buf.h"

#define GLUE_JOBS_PAGE 100          /* GetJobs maximum page size              */
#define GLUE_RUNS_PAGE 200          /* GetJobRuns maximum page size           */
#define GLUE_MAX_RUN_PAGES 10       /* per job: bounds work for very busy jobs */
#define GLUE_DEFAULT_TIMEOUT_MIN 2880.0 /* Glue's default job timeout (48 h)  */
#define GLUE_TIMEOUT_MARGIN_S 600.0

typedef struct {
    char *name;
    double timeout_s;
    int failed, in_window;
    bool truncated;                 /* run history was cut off at GLUE_MAX_RUN_PAGES */
    double last_when, last_started, last_exec;
    int last_attempt;
    char *last_id, *last_state, *last_error;
    double latest_started;          /* the job's most recent run, failed or not */
    char *latest_state;
    char *err;                      /* set when the job's runs could not be read */
} JobScan;

typedef struct {
    JobScan *v;
    size_t n, cap;
} JobList;

typedef struct {
    const AwsJsonClient *client;
    JobList *jobs;
    double cutoff;
} ScanCtx;

char *glue_dup_trunc(const char *s, size_t max) {
    size_t n;
    char *p;
    if (!s) return NULL;
    n = strlen(s);
    if (n > max) {
        n = max;
        while (n > 0 && (((unsigned char)s[n]) & 0xC0) == 0x80) n--; /* do not split a UTF-8 sequence */
    }
    p = (char *)malloc(n + 1);
    if (p) {
        memcpy(p, s, n);
        p[n] = '\0';
    }
    return p;
}

static void set_str(char **dst, const char *v, size_t max) {
    free(*dst);
    *dst = glue_dup_trunc(v, max);
}

static double num(const JsonValue *obj, const char *key) {
    return json_number_value(json_object_get(obj, key));
}

static void free_jobs(JobList *l) {
    size_t i;
    for (i = 0; i < l->n; i++) {
        JobScan *s = &l->v[i];
        free(s->name);
        free(s->last_id);
        free(s->last_state);
        free(s->last_error);
        free(s->latest_state);
        free(s->err);
    }
    free(l->v);
    memset(l, 0, sizeof(*l));
}

static bool jobs_push(JobList *l, const char *name, double timeout_min) {
    JobScan *s;
    if (l->n == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 128;
        JobScan *nv = (JobScan *)realloc(l->v, nc * sizeof(JobScan));
        if (!nv) return false;
        l->v = nv;
        l->cap = nc;
    }
    s = &l->v[l->n];
    memset(s, 0, sizeof(*s));
    s->name = glue_dup_trunc(name, 1024);
    if (!s->name) return false;
    s->timeout_s = (timeout_min > 0 ? timeout_min : GLUE_DEFAULT_TIMEOUT_MIN) * 60.0 + GLUE_TIMEOUT_MARGIN_S;
    l->n++;
    return true;
}

/* Build {"<name_key>":"<name>"[,"MaxResults":n][,"NextToken":"..."]} style bodies. */
static char *page_body(const char *name_key, const char *name, int page, const char *token) {
    SfBuf b = {0};
    sf_buf_str(&b, "{");
    if (name) {
        sf_buf_str(&b, "\"");
        sf_buf_str(&b, name_key);
        sf_buf_str(&b, "\":\"");
        sf_buf_json_escaped(&b, name);
        sf_buf_str(&b, "\",");
    }
    sf_buf_printf(&b, "\"MaxResults\":%d", page);
    if (token) {
        sf_buf_str(&b, ",\"NextToken\":\"");
        sf_buf_json_escaped(&b, token);
        sf_buf_str(&b, "\"");
    }
    sf_buf_str(&b, "}");
    return sf_buf_take(&b);
}

/* Sequential: NextToken chains cannot be parallelised. Also warms up the HTTP stack before the fan-out. */
static bool list_jobs(const AwsJsonClient *c, JobList *out, char *err, size_t cap) {
    char *token = NULL;
    for (;;) {
        char *body = page_body("", NULL, GLUE_JOBS_PAGE, token);
        JsonValue *root, *jobs;
        const char *next;
        size_t i;
        free(token);
        token = NULL;
        if (!body) {
            snprintf(err, cap, "Out of memory");
            return false;
        }
        root = aws_json_call(c, "GetJobs", body, err, cap);
        free(body);
        if (!root) return false;
        jobs = json_object_get(root, "Jobs");
        for (i = 0; jobs && jobs->type == JSON_ARRAY && i < jobs->u.array.count; i++) {
            const JsonValue *j = jobs->u.array.items[i];
            const char *name = json_string_value(json_object_get(j, "Name"));
            if (name && !jobs_push(out, name, num(j, "Timeout"))) {
                snprintf(err, cap, "Out of memory");
                json_free(root);
                return false;
            }
        }
        next = json_string_value(json_object_get(root, "NextToken"));
        token = (next && *next) ? glue_dup_trunc(next, 8192) : NULL;
        json_free(root);
        if (!token) return true;
    }
}

static bool is_failure_state(const char *st) {
    return st && (!strcmp(st, "FAILED") || !strcmp(st, "ERROR") || !strcmp(st, "TIMEOUT"));
}

/* Fold one page of runs into the job's counters. Returns the oldest StartedOn seen (1e300 if none). */
static double absorb_runs(JobScan *s, const JsonValue *runs, double cutoff) {
    double oldest = 1e300;
    size_t i;
    for (i = 0; runs && runs->type == JSON_ARRAY && i < runs->u.array.count; i++) {
        const JsonValue *r = runs->u.array.items[i];
        const char *state = json_string_value(json_object_get(r, "JobRunState"));
        double started = num(r, "StartedOn"), when = num(r, "CompletedOn");
        if (started > 0 && started < oldest) oldest = started;
        if (started > s->latest_started) {
            s->latest_started = started;
            set_str(&s->latest_state, state, 64);
        }
        if (when <= 0) when = num(r, "LastModifiedOn");
        if (when <= 0) when = started;
        if (when < cutoff) continue; /* finished (or last touched) before the window */
        s->in_window++;
        if (!is_failure_state(state)) continue;
        s->failed++;
        if (when > s->last_when) {
            s->last_when = when;
            s->last_started = started;
            s->last_exec = num(r, "ExecutionTime");
            s->last_attempt = (int)num(r, "Attempt");
            set_str(&s->last_id, json_string_value(json_object_get(r, "Id")), 128);
            set_str(&s->last_state, state, 64);
            set_str(&s->last_error, json_string_value(json_object_get(r, "ErrorMessage")), GLUE_ERR_MAX);
        }
    }
    return oldest;
}

/* One parallel task: read the runs of job i, newest first, until they fall out of the window. */
static void scan_job(void *vctx, size_t i) {
    ScanCtx *x = (ScanCtx *)vctx;
    JobScan *s = &x->jobs->v[i];
    double stop_before = x->cutoff - s->timeout_s;
    char *token = NULL, err[512];
    int pages = 0;
    for (;;) {
        char *body = page_body("JobName", s->name, GLUE_RUNS_PAGE, token);
        JsonValue *root;
        const char *next;
        double oldest;
        free(token);
        token = NULL;
        if (!body) {
            s->err = glue_dup_trunc("Out of memory", 64);
            return;
        }
        err[0] = '\0';
        root = aws_json_call(x->client, "GetJobRuns", body, err, sizeof(err));
        free(body);
        if (!root) {
            s->err = glue_dup_trunc(err[0] ? err : "GetJobRuns failed", 600);
            return;
        }
        oldest = absorb_runs(s, json_object_get(root, "JobRuns"), x->cutoff);
        next = json_string_value(json_object_get(root, "NextToken"));
        token = (next && *next) ? glue_dup_trunc(next, 8192) : NULL;
        json_free(root);
        pages++;
        if (!token || oldest < stop_before) break; /* done, or everything further back is too old to matter */
        if (pages >= GLUE_MAX_RUN_PAGES) {
            s->truncated = true;
            break;
        }
    }
    free(token);
}

void glue_put_str(SfBuf *b, const char *v) {
    if (!v) {
        sf_buf_str(b, "null");
        return;
    }
    sf_buf_str(b, "\"");
    sf_buf_json_escaped(b, v);
    sf_buf_str(b, "\"");
}

void glue_put_time(SfBuf *b, double t) {
    char buf[32];
    time_t tt = (time_t)t;
    struct tm u;
    int ok;
    if (t <= 0) {
        sf_buf_str(b, "null");
        return;
    }
#ifdef _WIN32
    ok = gmtime_s(&u, &tt) == 0;
#else
    ok = gmtime_r(&tt, &u) != NULL;
#endif
    if (!ok || !strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &u)) {
        sf_buf_str(b, "null");
        return;
    }
    sf_buf_printf(b, "\"%s\"", buf);
}

static int cmp_recent_failure(const void *a, const void *b) {
    const JobScan *x = *(const JobScan *const *)a, *y = *(const JobScan *const *)b;
    if (x->last_when != y->last_when) return x->last_when < y->last_when ? 1 : -1;
    return y->failed - x->failed;
}

static void emit_job(SfBuf *b, const JobScan *s) {
    sf_buf_str(b, "{\"job_name\":");
    glue_put_str(b, s->name);
    sf_buf_printf(b, ",\"failed_runs\":%d,\"runs_in_window\":%d,\"last_failure\":{\"run_id\":", s->failed,
                  s->in_window);
    glue_put_str(b, s->last_id);
    sf_buf_str(b, ",\"state\":");
    glue_put_str(b, s->last_state);
    sf_buf_str(b, ",\"started_on\":");
    glue_put_time(b, s->last_started);
    sf_buf_str(b, ",\"failed_at\":");
    glue_put_time(b, s->last_when);
    sf_buf_printf(b, ",\"attempt\":%d,\"execution_seconds\":%.0f,\"error_message\":", s->last_attempt, s->last_exec);
    glue_put_str(b, s->last_error);
    sf_buf_str(b, "},\"latest_run\":{\"state\":");
    glue_put_str(b, s->latest_state);
    sf_buf_str(b, ",\"started_on\":");
    glue_put_time(b, s->latest_started);
    sf_buf_str(b, "}");
    if (s->truncated) sf_buf_str(b, ",\"history_truncated\":true");
    sf_buf_str(b, "}");
}

static char *render(const JobList *l, int hours, double now, double cutoff, size_t failing, size_t errors) {
    SfBuf b = {0};
    const JobScan **order = (const JobScan **)malloc((failing ? failing : 1) * sizeof(*order));
    size_t i, k = 0;
    bool first;
    if (!order) return NULL;
    for (i = 0; i < l->n; i++)
        if (l->v[i].failed > 0) order[k++] = &l->v[i];
    qsort(order, k, sizeof(*order), cmp_recent_failure);
    sf_buf_printf(&b, "{\"window_hours\":%d,\"since\":", hours);
    glue_put_time(&b, cutoff);
    sf_buf_str(&b, ",\"generated_at\":");
    glue_put_time(&b, now);
    sf_buf_printf(&b, ",\"failure_states\":[\"FAILED\",\"ERROR\",\"TIMEOUT\"],\"jobs_scanned\":%d,"
                      "\"jobs_with_failures\":%d,\"jobs\":[",
                  (int)l->n, (int)failing);
    for (i = 0; i < k; i++) {
        if (i) sf_buf_str(&b, ",");
        emit_job(&b, order[i]);
    }
    sf_buf_printf(&b, "],\"errors\":[");
    first = true;
    for (i = 0; errors && i < l->n; i++) {
        if (!l->v[i].err) continue;
        sf_buf_str(&b, first ? "{\"job_name\":" : ",{\"job_name\":");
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

char *glue_list_failed_jobs(AwsJsonClient *client, int hours, int concurrency, char *err, size_t cap) {
    JobList jobs = {0};
    ScanCtx ctx;
    double now;
    size_t i, failing = 0, errors = 0;
    char *out;
    if (hours < 1) hours = GLUE_DEFAULT_WINDOW_HOURS;
    if (hours > GLUE_MAX_WINDOW_HOURS) hours = GLUE_MAX_WINDOW_HOURS;
    if (!aws_json_refresh(client, err, cap)) return NULL;
    now = (double)time(NULL);
    if (!list_jobs(client, &jobs, err, cap)) {
        free_jobs(&jobs);
        return NULL;
    }
    ctx.client = client;
    ctx.jobs = &jobs;
    ctx.cutoff = now - (double)hours * 3600.0;
    glue_parallel_for(jobs.n, concurrency, scan_job, &ctx);
    for (i = 0; i < jobs.n; i++) {
        if (jobs.v[i].failed > 0) failing++;
        if (jobs.v[i].err) errors++;
    }
    if (jobs.n > 0 && errors == jobs.n) { /* nothing could be read: report the cause instead of an empty answer */
        snprintf(err, cap, "GetJobRuns failed for all %d jobs; first error: %s", (int)jobs.n, jobs.v[0].err);
        free_jobs(&jobs);
        return NULL;
    }
    out = render(&jobs, hours, now, ctx.cutoff, failing, errors);
    if (!out) snprintf(err, cap, "Out of memory");
    free_jobs(&jobs);
    return out;
}
