/*
 * glue_logs.c - CloudWatch logs of a Glue job run
 *
 * Per log group (in parallel): DescribeLogStreams with the run id as prefix finds the
 * driver stream, then one GetLogEvents with startFromHead=false returns its tail, so
 * even very large logs cost two requests.
 *
 * Line budget constraint: < 450 lines
 */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "glue_logs.h"
#include "glue_internal.h"
#include "glue_pool.h"

#define LOGS_MAX_GROUPS 3
#define LOGS_LINE_MAX 4000          /* bytes kept per log event (a traceback is one event) */
#define LOGS_STREAM_BUDGET 120000   /* bytes of log text returned per stream             */
#define LOGS_GREP_SCAN 2000         /* events read when grep is used (CloudWatch allows 10000) */
#define LOGS_STREAM_LIST 50
#define LOGS_STREAMS_SHOWN 10
#define LOGS_MAX_TERMS 8

typedef struct {
    char *name;
    SfBuf out;        /* JSON object for this group */
    bool hard_error;  /* a failure other than "group does not exist" */
    bool has_logs;
    char err[512];
} Group;

typedef struct {
    const AwsJsonClient *logs;
    const char *run_id;
    const char *grep;
    int max_lines;
    Group *groups;
} Ctx;

static const char *str(const JsonValue *o, const char *k) {
    return json_string_value(json_object_get(o, k));
}

static double num(const JsonValue *o, const char *k) {
    return json_number_value(json_object_get(o, k));
}

static bool run_id_ok(const char *s) {
    size_t n = s ? strlen(s) : 0, i;
    if (n < 4 || n > 256) return false;
    for (i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '_' && s[i] != '-') return false;
    return true;
}

/* Does this stream belong to the run? "jr_1" must not match the stream of "jr_1_attempt_1". */
static bool belongs(const char *name, const char *run_id) {
    size_t n = strlen(run_id);
    if (strncmp(name, run_id, n) != 0) return false;
    if (name[n] == '\0' || name[n] == '-') return true;
    return name[n] == '_' && isdigit((unsigned char)name[n + 1]); /* executor streams: <run id>_1 */
}

static bool is_driver(const char *name, const char *run_id) {
    size_t n = strlen(run_id);
    return name[n] == '\0' || strcmp(name + n, "-driver") == 0;
}

static bool ci_contains(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    if (n == 0) return true;
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < n && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == n) return true;
    }
    return false;
}

/* True when msg contains any of the '|' separated terms of grep (always true without grep). */
static bool matches(const char *msg, const char *grep) {
    char buf[GLUE_LOGS_MAX_GREP + 1], *p, *term;
    int count = 0;
    if (!grep || !*grep) return true;
    snprintf(buf, sizeof(buf), "%s", grep);
    for (p = buf; p && count < LOGS_MAX_TERMS; count++) {
        term = p;
        p = strchr(p, '|');
        if (p) *p++ = '\0';
        if (*term && ci_contains(msg, term)) return true;
    }
    return false;
}

static void fmt_ms(double ms, char *buf, size_t cap) {
    time_t t = (time_t)(ms / 1000.0);
    struct tm u;
    int ok;
#ifdef _WIN32
    ok = gmtime_s(&u, &t) == 0;
#else
    ok = gmtime_r(&t, &u) != NULL;
#endif
    if (!ok || !strftime(buf, cap, "%Y-%m-%dT%H:%M:%SZ", &u)) snprintf(buf, cap, "?");
}

#define LOGS_FRAMES_KEPT 4 /* stack frames kept at the start of each run of "\tat ..." lines */

/* Collapse each long run of Java stack frames ("\tat pkg.Class.method(File.java:1)") to its first few lines and a
 * count. The exception message and the Python frames around them stay. Returns malloc'd text, or NULL on OOM. */
static char *compact_frames(const char *s) {
    SfBuf b = {0};
    const char *p = s;
    int run = 0;
    unsigned long omitted = 0;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) + 1 : strlen(p);
        bool frame = len > 4 && p[0] == '\t' && p[1] == 'a' && p[2] == 't' && p[3] == ' ';
        if (frame) {
            if (++run <= LOGS_FRAMES_KEPT) sf_buf_add(&b, p, len);
            else omitted++;
        } else {
            if (omitted) {
                if (b.len && b.p[b.len - 1] != '\n') sf_buf_str(&b, "\n");
                sf_buf_printf(&b, "\t... %lu more stack frames omitted\n", omitted);
            }
            run = 0;
            omitted = 0;
            sf_buf_add(&b, p, len);
        }
        p += len;
    }
    if (omitted) {
        if (b.len && b.p[b.len - 1] != '\n') sf_buf_str(&b, "\n");
        sf_buf_printf(&b, "\t... %lu more stack frames omitted\n", omitted);
    }
    return sf_buf_take(&b);
}

/* Copy of s limited to about max bytes. A longer event first has its Java stack frames collapsed; if it is still
 * too long it keeps its start and its end with a marker between. Never splits a UTF-8 sequence. */
static char *dup_headtail(const char *s, size_t max) {
    size_t n, head, tail_start, keep_tail;
    char marker[48], *p, *compact;
    const char *src;
    if (!s) return NULL;
    n = strlen(s);
    if (n <= max) return glue_dup_trunc(s, max);
    compact = compact_frames(s);
    src = compact ? compact : s;
    n = strlen(src);
    if (compact && n <= max) return compact;
    head = max / 2;
    while (head > 0 && (((unsigned char)src[head]) & 0xC0) == 0x80)
        head--;
    tail_start = n - (max - head);
    while (src[tail_start] && (((unsigned char)src[tail_start]) & 0xC0) == 0x80)
        tail_start++;
    snprintf(marker, sizeof(marker), "\n[... %lu bytes omitted ...]\n", (unsigned long)(tail_start - head));
    keep_tail = n - tail_start;
    p = (char *)malloc(head + strlen(marker) + keep_tail + 1);
    if (p) {
        memcpy(p, src, head);
        memcpy(p + head, marker, strlen(marker));
        memcpy(p + head + strlen(marker), src + tail_start, keep_tail);
        p[head + strlen(marker) + keep_tail] = '\0';
    }
    free(compact);
    return p;
}

static char *body_for(const char *group, const char *stream, const char *prefix, int limit) {
    SfBuf b = {0};
    sf_buf_str(&b, "{\"logGroupName\":\"");
    sf_buf_json_escaped(&b, group);
    if (stream) {
        sf_buf_str(&b, "\",\"logStreamName\":\"");
        sf_buf_json_escaped(&b, stream);
        sf_buf_printf(&b, "\",\"startFromHead\":false,\"limit\":%d}", limit);
    } else {
        sf_buf_str(&b, "\",\"logStreamNamePrefix\":\"");
        sf_buf_json_escaped(&b, prefix);
        sf_buf_printf(&b, "\",\"limit\":%d}", limit);
    }
    return sf_buf_take(&b);
}

/* Append {"stream":...,"log":"..."} with the last max_lines (matching) events of one stream. */
static bool tail_stream(const Ctx *x, Group *g, const char *stream, bool first, char *err, size_t cap) {
    int fetch = (x->grep && *x->grep) ? LOGS_GREP_SCAN : x->max_lines;
    char *body = body_for(g->name, stream, NULL, fetch);
    JsonValue *root;
    const JsonValue *events;
    SfBuf text = {0};
    size_t n, i, used = 0;
    int np = 0, k;
    int *pick;
    bool cut = false;
    if (!body) {
        snprintf(err, cap, "Out of memory");
        return false;
    }
    root = aws_json_call(x->logs, "GetLogEvents", body, err, cap);
    free(body);
    if (!root) return false;
    events = json_object_get(root, "events");
    n = (events && events->type == JSON_ARRAY) ? events->u.array.count : 0;
    pick = (int *)malloc(sizeof(int) * (size_t)x->max_lines);
    if (!pick) {
        json_free(root);
        snprintf(err, cap, "Out of memory");
        return false;
    }
    /* Walk from the newest event back, so the tail is what survives the line and byte limits. */
    for (i = n; i-- > 0 && np < x->max_lines;) {
        const char *msg = str(events->u.array.items[i], "message");
        size_t len;
        if (!msg || !matches(msg, x->grep)) continue;
        len = strlen(msg);
        if (len > LOGS_LINE_MAX) len = LOGS_LINE_MAX;
        if (used + len + 24 > LOGS_STREAM_BUDGET && np > 0) {
            cut = true;
            break;
        }
        used += len + 24;
        pick[np++] = (int)i;
    }
    for (k = np; k-- > 0;) {
        const JsonValue *ev = events->u.array.items[pick[k]];
        char t[32], *line = dup_headtail(str(ev, "message"), LOGS_LINE_MAX);
        size_t len = line ? strlen(line) : 0;
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' || line[len - 1] == ' '))
            line[--len] = '\0';
        fmt_ms(num(ev, "timestamp"), t, sizeof(t));
        sf_buf_str(&text, t);
        sf_buf_str(&text, " ");
        sf_buf_str(&text, line ? line : "");
        sf_buf_str(&text, "\n");
        free(line);
    }
    sf_buf_str(&g->out, first ? "{\"stream\":" : ",{\"stream\":");
    glue_put_str(&g->out, stream);
    sf_buf_printf(&g->out, ",\"events_read\":%d,\"lines_returned\":%d", (int)n, np);
    if (cut) sf_buf_str(&g->out, ",\"cut_at_size_limit\":true");
    sf_buf_str(&g->out, ",\"log\":\"");
    sf_buf_json_escaped(&g->out, text.p ? text.p : "");
    sf_buf_str(&g->out, "\"}");
    sf_buf_free(&text);
    free(pick);
    json_free(root);
    return true;
}

static void group_json_head(Group *g, const char *status) {
    sf_buf_str(&g->out, "{\"log_group\":");
    glue_put_str(&g->out, g->name);
    sf_buf_str(&g->out, ",\"status\":\"");
    sf_buf_str(&g->out, status);
    sf_buf_str(&g->out, "\"");
}

/* Parallel task: one log group. */
static void group_task(void *vctx, size_t gi) {
    const Ctx *x = (const Ctx *)vctx;
    Group *g = &x->groups[gi];
    char *body = body_for(g->name, NULL, x->run_id, LOGS_STREAM_LIST);
    JsonValue *root;
    const JsonValue *arr;
    const char *pick[2] = {NULL, NULL};
    char *picked_copy[2] = {NULL, NULL};
    int np = 0, shown = 0, p;
    double newest = -1;
    const char *newest_name = NULL;
    size_t i;
    SfBuf names = {0};
    if (!body) {
        g->hard_error = true;
        snprintf(g->err, sizeof(g->err), "Out of memory");
        return;
    }
    root = aws_json_call(x->logs, "DescribeLogStreams", body, g->err, sizeof(g->err));
    free(body);
    if (!root) {
        if (strstr(g->err, "ResourceNotFoundException")) {
            group_json_head(g, "log_group_not_found");
            sf_buf_str(&g->out, "}");
        } else {
            g->hard_error = true;
            group_json_head(g, "error");
            sf_buf_str(&g->out, ",\"error\":");
            glue_put_str(&g->out, g->err);
            sf_buf_str(&g->out, "}");
        }
        return;
    }
    arr = json_object_get(root, "logStreams");
    sf_buf_str(&names, "[");
    for (i = 0; arr && arr->type == JSON_ARRAY && i < arr->u.array.count; i++) {
        const JsonValue *s = arr->u.array.items[i];
        const char *name = str(s, "logStreamName");
        double last = num(s, "lastEventTimestamp");
        if (!name || !belongs(name, x->run_id)) continue;
        if (shown < LOGS_STREAMS_SHOWN) {
            sf_buf_str(&names, shown ? "," : "");
            glue_put_str(&names, name);
            shown++;
        }
        if (is_driver(name, x->run_id) && np < 2) pick[np++] = name;
        if (last >= newest) {
            newest = last;
            newest_name = name;
        }
    }
    sf_buf_str(&names, "]");
    if (np == 0 && newest_name) pick[np++] = newest_name; /* no driver stream: use the most recently written one */
    if (np == 0) {
        group_json_head(g, "no_streams_for_run");
        sf_buf_str(&g->out, "}");
    } else {
        bool first = true, ok = true;
        for (p = 0; p < np; p++) /* copy: pick[] points into root, which stays alive until the end */
            picked_copy[p] = glue_dup_trunc(pick[p], 512);
        group_json_head(g, "ok");
        sf_buf_str(&g->out, ",\"streams_available\":");
        sf_buf_str(&g->out, names.p ? names.p : "[]");
        sf_buf_str(&g->out, ",\"streams\":[");
        for (p = 0; p < np && ok; p++) {
            if (!picked_copy[p]) continue;
            ok = tail_stream(x, g, picked_copy[p], first, g->err, sizeof(g->err));
            first = false;
        }
        sf_buf_str(&g->out, "]");
        if (!ok) {
            g->hard_error = true;
            sf_buf_str(&g->out, ",\"error\":");
            glue_put_str(&g->out, g->err);
        } else {
            g->has_logs = true;
        }
        sf_buf_str(&g->out, "}");
        for (p = 0; p < np; p++)
            free(picked_copy[p]);
    }
    sf_buf_free(&names);
    json_free(root);
}

/* Parallel task for groups 1..n-1 (group 0 is handled first, on the calling thread). */
static void group_task_rest(void *vctx, size_t i) {
    group_task(vctx, i + 1);
}

/* GetJobRun summary; returns the job's log group (malloc'd) or NULL. Appends "run":{...} or "run_error". */
static char *describe_run(AwsJsonClient *glue, const char *job_name, const char *run_id, SfBuf *out) {
    SfBuf b = {0};
    char err[512] = "", *body, *log_group = NULL;
    JsonValue *root;
    const JsonValue *r;
    sf_buf_str(&b, "{\"JobName\":\"");
    sf_buf_json_escaped(&b, job_name);
    sf_buf_str(&b, "\",\"RunId\":\"");
    sf_buf_json_escaped(&b, run_id);
    sf_buf_str(&b, "\"}");
    body = sf_buf_take(&b);
    if (!body || !aws_json_refresh(glue, err, sizeof(err))) {
        free(body);
        sf_buf_str(out, ",\"run_error\":");
        glue_put_str(out, err[0] ? err : "Out of memory");
        return NULL;
    }
    root = aws_json_call(glue, "GetJobRun", body, err, sizeof(err));
    free(body);
    if (!root) {
        sf_buf_str(out, ",\"run_error\":");
        glue_put_str(out, err);
        return NULL;
    }
    r = json_object_get(root, "JobRun");
    {
        char *msg = glue_dup_trunc(str(r, "ErrorMessage"), GLUE_ERR_MAX);
        sf_buf_str(out, ",\"run\":{\"state\":");
        glue_put_str(out, str(r, "JobRunState"));
        sf_buf_printf(out, ",\"attempt\":%d,\"started_on\":", (int)num(r, "Attempt"));
        glue_put_time(out, num(r, "StartedOn"));
        sf_buf_str(out, ",\"completed_on\":");
        glue_put_time(out, num(r, "CompletedOn"));
        sf_buf_printf(out, ",\"execution_seconds\":%.0f,\"error_message\":", num(r, "ExecutionTime"));
        glue_put_str(out, msg);
        sf_buf_str(out, ",\"glue_version\":");
        glue_put_str(out, str(r, "GlueVersion"));
        sf_buf_str(out, ",\"worker_type\":");
        glue_put_str(out, str(r, "WorkerType"));
        sf_buf_printf(out, ",\"number_of_workers\":%d,\"log_group_name\":", (int)num(r, "NumberOfWorkers"));
        glue_put_str(out, str(r, "LogGroupName"));
        sf_buf_str(out, "}");
        free(msg);
    }
    log_group = glue_dup_trunc(str(r, "LogGroupName"), 256);
    json_free(root);
    return log_group;
}

static char *join(const char *a, const char *b) {
    size_t n = strlen(a) + strlen(b) + 2;
    char *s = (char *)malloc(n);
    if (s) snprintf(s, n, "%s%s%s", a, (a[0] && a[strlen(a) - 1] != '/') ? "/" : "", b);
    return s;
}

char *glue_get_job_run_logs(AwsJsonClient *glue, AwsJsonClient *logs, const char *run_id, const char *job_name,
                            int max_lines, const char *grep, int concurrency, char *err, size_t cap) {
    SfBuf out = {0};
    Group groups[LOGS_MAX_GROUPS];
    Ctx ctx;
    char *custom = NULL;
    size_t ng = 0, i, failed = 0;
    bool any_logs = false;
    memset(groups, 0, sizeof(groups));
    if (!run_id_ok(run_id)) {
        snprintf(err, cap, "job_run_id must look like jr_<hex> (letters, digits, '_' and '-')");
        return NULL;
    }
    if (grep && strlen(grep) > GLUE_LOGS_MAX_GREP) {
        snprintf(err, cap, "grep is limited to %d characters", GLUE_LOGS_MAX_GREP);
        return NULL;
    }
    if (max_lines < 1) max_lines = GLUE_LOGS_DEFAULT_LINES;
    if (max_lines > GLUE_LOGS_MAX_LINES) max_lines = GLUE_LOGS_MAX_LINES;
    if (!aws_json_refresh(logs, err, cap)) return NULL;

    sf_buf_str(&out, "{\"job_run_id\":");
    glue_put_str(&out, run_id);
    sf_buf_str(&out, ",\"job_name\":");
    glue_put_str(&out, job_name && *job_name ? job_name : NULL);
    if (job_name && *job_name) {
        char *lg = describe_run(glue, job_name, run_id, &out);
        if (lg && *lg && strcmp(lg, "/aws-glue/jobs/") != 0) custom = lg; /* secure logging: custom group prefix */
        else free(lg);
    }
    if (custom) {
        groups[ng++].name = join(custom, "error");
        groups[ng++].name = join(custom, "output");
    } else {
        groups[ng++].name = join("/aws-glue/jobs", "error");
        groups[ng++].name = join("/aws-glue/jobs", "output");
        groups[ng++].name = join("/aws-glue/jobs", "logs-v2");
    }
    free(custom);
    ctx.logs = logs;
    ctx.run_id = run_id;
    ctx.grep = grep;
    ctx.max_lines = max_lines;
    ctx.groups = groups;
    for (i = 0; i < ng; i++)
        if (!groups[i].name) {
            snprintf(err, cap, "Out of memory");
            goto fail;
        }
    /* The first group runs alone: its request initialises the HTTP stack (libcurl's global init is not
     * thread-safe) before the remaining groups run in parallel. */
    group_task(&ctx, 0);
    glue_parallel_for(ng - 1, concurrency, group_task_rest, &ctx);

    sf_buf_printf(&out, ",\"max_lines\":%d,\"grep\":", max_lines);
    glue_put_str(&out, grep && *grep ? grep : NULL);
    sf_buf_str(&out, ",\"log_groups\":[");
    for (i = 0; i < ng; i++) {
        if (i) sf_buf_str(&out, ",");
        sf_buf_str(&out, groups[i].out.p ? groups[i].out.p : "{}");
        if (groups[i].hard_error) failed++;
        if (groups[i].has_logs) any_logs = true;
    }
    sf_buf_str(&out, "]");
    if (!any_logs && failed == ng) { /* every group failed for a reason other than "not found" */
        snprintf(err, cap, "Could not read CloudWatch logs: %s", groups[0].err);
        goto fail;
    }
    if (!any_logs)
        sf_buf_str(&out, ",\"hint\":\"No log streams were found for this run. Check that the run is inside the log "
                         "retention period, that the region matches, and that job logging is enabled (continuous "
                         "logging writes to /aws-glue/jobs/logs-v2). Pass job_name so a custom log group is used.\"");
    sf_buf_str(&out, "}");
    if (out.oom) {
        snprintf(err, cap, "Out of memory");
        goto fail;
    }
    for (i = 0; i < ng; i++) {
        free(groups[i].name);
        sf_buf_free(&groups[i].out);
    }
    return sf_buf_take(&out);
fail:
    for (i = 0; i < LOGS_MAX_GROUPS; i++) {
        free(groups[i].name);
        sf_buf_free(&groups[i].out);
    }
    sf_buf_free(&out);
    return NULL;
}
