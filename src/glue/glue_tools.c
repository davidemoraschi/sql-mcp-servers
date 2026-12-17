/*
 * glue_tools.c - MCP tool catalogue and handlers for the Glue server
 *
 * Line budget constraint: < 250 lines
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "glue_tools.h"
#include "glue_jobs.h"
#include "sfn_executions.h"
#include "glue_logs.h"
#include "rdbms_tools.h"
#include "sf_buf.h"

#define SERVER_NAME "glue-mcp-server"
#define SERVER_VERSION "1.0.0"
#define TOOL_FAILED_JOBS "glue_list_failed_jobs"
#define TOOL_JOB_RUNS "glue_get_job_runs"
#define TOOL_SFN_FAILED "sfn_list_failed_executions"
#define TOOL_RUN_LOGS "glue_get_job_run_logs"

static AwsJsonClient *g_client; /* Glue */
static AwsJsonClient *g_sfn;    /* Step Functions */
static AwsJsonClient *g_logs;   /* CloudWatch Logs */
static int g_concurrency = 8;

void glue_tools_configure(const GlueToolsConfig *config) {
    g_client = config->glue;
    g_sfn = config->sfn;
    g_logs = config->logs;
    g_concurrency = config->concurrency > 0 ? config->concurrency : 1;
}

void tools_handle_initialize(const char *id) {
    json_rpc_send_result(id, "{\"protocolVersion\":\"2025-11-25\",\"serverInfo\":{\"name\":\"" SERVER_NAME
                             "\",\"version\":\"" SERVER_VERSION "\"},\"capabilities\":{\"tools\":{\"listChanged\":false}}}");
}

void tools_handle_discover(const char *id) {
    json_rpc_send_result(id, "{\"protocolVersion\":\"2026-07-28\",\"serverInfo\":{\"name\":\"" SERVER_NAME
                             "\",\"version\":\"" SERVER_VERSION "\"},\"capabilities\":{\"tools\":{\"listChanged\":false}}}");
}

void tools_handle_list(const char *id) {
    json_rpc_send_result(
        id,
        "{\"ttlMs\":300000,\"cacheScope\":\"public\",\"tools\":["
        "{\"name\":\"" TOOL_FAILED_JOBS "\","
        "\"description\":\"List the AWS Glue jobs that had at least one failed run in the last N hours (default 24). "
        "A run counts as failed when its state is FAILED, ERROR or TIMEOUT. Returns jobs ordered by most recent "
        "failure first. For each job: failed_runs, runs_in_window, the last failure (run_id, state, started_on, "
        "failed_at, attempt, execution_seconds, error_message) and latest_run, the state of the job's newest run, "
        "which shows whether the job has recovered since. Jobs whose runs could not be read are listed under "
        "errors. Job runs are fetched in parallel.\","
        "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
        "\"hours\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":2160,\"default\":24,"
        "\"description\":\"Look-back window in hours (Glue keeps 90 days of run history)\"}},"
        "\"additionalProperties\":false},"
        "\"annotations\":{\"readOnlyHint\":true,\"idempotentHint\":true,\"openWorldHint\":true}},"
        "{\"name\":\"" TOOL_JOB_RUNS "\","
        "\"description\":\"Run history of one AWS Glue job: the runs that started in the last N hours (default 24), "
        "newest first, up to max_runs (default 50), with a count per run state. For each run: run_id, state, attempt, "
        "started_on, completed_on, execution_seconds and error_message. Use it to investigate a job reported by "
        "glue_list_failed_jobs, for example to see whether failures are constant or intermittent.\","
        "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
        "\"job_name\":{\"type\":\"string\",\"description\":\"Exact name of the Glue job\"},"
        "\"hours\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":2160,\"default\":24,"
        "\"description\":\"Look-back window in hours, counted from each run's start\"},"
        "\"max_runs\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":500,\"default\":50,"
        "\"description\":\"Maximum number of runs to return\"}},"
        "\"required\":[\"job_name\"],\"additionalProperties\":false},"
        "\"annotations\":{\"readOnlyHint\":true,\"idempotentHint\":true,\"openWorldHint\":true}},"
        "{\"name\":\"" TOOL_SFN_FAILED "\","
        "\"description\":\"List the AWS Step Functions state machines that had at least one execution end FAILED or "
        "TIMED_OUT in the last N hours (default 24), with the AWS Glue job that failed inside each execution. "
        "State machines are ordered by most recent failure first. For the newest detail_limit failed executions of "
        "each state machine (default 3) it returns the execution name and ARN, times, the Step Functions error and "
        "cause, final_state (the last state entered) and glue_job_failures: for every failed Glue task the state "
        "name, job_name, job_run_id, job_run_state and the Glue job's error_message. latest_execution shows whether "
        "the state machine has recovered. Express state machines are skipped. Use glue_get_job_runs with a "
        "job_name from the result to see that job's run history.\","
        "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
        "\"hours\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":2160,\"default\":24,"
        "\"description\":\"Look-back window in hours, based on when each execution stopped\"},"
        "\"detail_limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":20,\"default\":3,"
        "\"description\":\"Failed executions to describe in detail per state machine (newest first); "
        "failed_executions always counts all of them\"}},"
        "\"additionalProperties\":false},"
        "\"annotations\":{\"readOnlyHint\":true,\"idempotentHint\":true,\"openWorldHint\":true}},"
        "{\"name\":\"" TOOL_RUN_LOGS "\","
        "\"description\":\"Read the CloudWatch logs of one AWS Glue job run, to investigate why it failed. Takes the "
        "run id (jr_...) reported by glue_list_failed_jobs, glue_get_job_runs or sfn_list_failed_executions. Returns "
        "the last max_lines lines of the driver log from the error group (stderr: Python tracebacks, Spark errors), "
        "the output group (stdout: the script's prints) and, when continuous logging is enabled, logs-v2. Pass "
        "job_name as well to also get the run's state, error message and Glue settings, and to use a custom log "
        "group. Use grep with '|' separated terms (for example 'error|exception|traceback') to keep only matching "
        "lines from a long log. Logs can contain sensitive data.\","
        "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
        "\"job_run_id\":{\"type\":\"string\",\"description\":\"Glue job run id, for example jr_3c275f5f...\"},"
        "\"job_name\":{\"type\":\"string\",\"description\":\"Name of the Glue job (optional but recommended)\"},"
        "\"max_lines\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":1000,\"default\":150,"
        "\"description\":\"Number of log lines to return per stream, newest last\"},"
        "\"grep\":{\"type\":\"string\",\"maxLength\":128,"
        "\"description\":\"Case-insensitive terms separated by |; only lines containing one of them are returned\"}},"
        "\"required\":[\"job_run_id\"],\"additionalProperties\":false},"
        "\"annotations\":{\"readOnlyHint\":true,\"idempotentHint\":true,\"openWorldHint\":true}}"
        "]}");
}

/* Tool execution error: a normal result with isError=true so the model can read the message. */
static void send_tool_error(const char *id, const char *message) {
    SfBuf b = {0};
    sf_buf_str(&b, "{\"resultType\":\"complete\",\"isError\":true,\"content\":[{\"type\":\"text\",\"text\":\"");
    sf_buf_json_escaped(&b, message);
    sf_buf_str(&b, "\"}]}");
    if (b.oom) {
        json_rpc_send_error(id, JSONRPC_ERR_INTERNAL, "Out of memory", NULL);
    } else {
        json_rpc_send_result(id, b.p);
    }
    sf_buf_free(&b);
}

/* json is an object; it is sent both as text (all clients) and as structuredContent. */
static void send_tool_json(const char *id, const char *json) {
    SfBuf b = {0};
    sf_buf_str(&b, "{\"resultType\":\"complete\",\"content\":[{\"type\":\"text\",\"text\":\"");
    sf_buf_json_escaped(&b, json);
    sf_buf_str(&b, "\"}],\"structuredContent\":");
    sf_buf_str(&b, json);
    sf_buf_str(&b, "}");
    if (b.oom) {
        json_rpc_send_error(id, JSONRPC_ERR_INTERNAL, "Out of memory", NULL);
    } else {
        json_rpc_send_result(id, b.p);
    }
    sf_buf_free(&b);
}

static void call_failed_jobs(const char *id, const JsonValue *args) {
    int hours = GLUE_DEFAULT_WINDOW_HOURS;
    char err[2048] = "";
    char *json;
    const JsonValue *v_hours = json_object_get(args, "hours");
    if (v_hours && v_hours->type != JSON_NULL) {
        double h = json_number_value(v_hours);
        if (v_hours->type != JSON_NUMBER || h < 1 || h > GLUE_MAX_WINDOW_HOURS) {
            json_rpc_send_error(id, JSONRPC_ERR_INVALID_PARAMS, "hours must be an integer between 1 and 2160", NULL);
            return;
        }
        hours = (int)h;
    }
    if (!g_client) {
        send_tool_error(id, "Glue client is not configured");
        return;
    }
    json = glue_list_failed_jobs(g_client, hours, g_concurrency, err, sizeof(err));
    if (!json) {
        send_tool_error(id, err[0] ? err : "Glue request failed");
        return;
    }
    send_tool_json(id, json);
    free(json);
}

/* Optional integer argument in [lo, hi]. Returns false (after sending the error) when it is present but invalid. */
static bool int_arg(const char *id, const JsonValue *args, const char *key, int lo, int hi, int *out) {
    const JsonValue *v = json_object_get(args, key);
    char msg[96];
    if (!v || v->type == JSON_NULL) return true;
    if (v->type != JSON_NUMBER || v->u.number < lo || v->u.number > hi) {
        snprintf(msg, sizeof(msg), "%s must be an integer between %d and %d", key, lo, hi);
        json_rpc_send_error(id, JSONRPC_ERR_INVALID_PARAMS, msg, NULL);
        return false;
    }
    *out = (int)v->u.number;
    return true;
}

static void call_job_runs(const char *id, const JsonValue *args) {
    int hours = GLUE_DEFAULT_WINDOW_HOURS, max_runs = GLUE_DEFAULT_MAX_RUNS;
    const char *job = json_string_value(json_object_get(args, "job_name"));
    char err[2048] = "";
    char *json;
    if (!job || !*job) {
        json_rpc_send_error(id, JSONRPC_ERR_INVALID_PARAMS, "job_name is required", NULL);
        return;
    }
    if (!int_arg(id, args, "hours", 1, GLUE_MAX_WINDOW_HOURS, &hours) ||
        !int_arg(id, args, "max_runs", 1, GLUE_MAX_MAX_RUNS, &max_runs))
        return;
    if (!g_client) {
        send_tool_error(id, "Glue client is not configured");
        return;
    }
    json = glue_get_job_runs(g_client, job, hours, max_runs, err, sizeof(err));
    if (!json) {
        send_tool_error(id, err[0] ? err : "Glue request failed");
        return;
    }
    send_tool_json(id, json);
    free(json);
}

static void call_sfn_failed(const char *id, const JsonValue *args) {
    int hours = GLUE_DEFAULT_WINDOW_HOURS, limit = SFN_DEFAULT_DETAIL_LIMIT;
    char err[2048] = "";
    char *json;
    if (!int_arg(id, args, "hours", 1, GLUE_MAX_WINDOW_HOURS, &hours) ||
        !int_arg(id, args, "detail_limit", 1, SFN_MAX_DETAIL_LIMIT, &limit))
        return;
    if (!g_sfn) {
        send_tool_error(id, "Step Functions client is not configured");
        return;
    }
    json = sfn_list_failed_executions(g_sfn, hours, limit, g_concurrency, err, sizeof(err));
    if (!json) {
        send_tool_error(id, err[0] ? err : "Step Functions request failed");
        return;
    }
    send_tool_json(id, json);
    free(json);
}

static void call_run_logs(const char *id, const JsonValue *args) {
    const char *run_id = json_string_value(json_object_get(args, "job_run_id"));
    const char *job = json_string_value(json_object_get(args, "job_name"));
    const char *grep = json_string_value(json_object_get(args, "grep"));
    int max_lines = GLUE_LOGS_DEFAULT_LINES;
    char err[2048] = "";
    char *json;
    if (!run_id || !*run_id) {
        json_rpc_send_error(id, JSONRPC_ERR_INVALID_PARAMS, "job_run_id is required", NULL);
        return;
    }
    if (!int_arg(id, args, "max_lines", 1, GLUE_LOGS_MAX_LINES, &max_lines)) return;
    if (!g_logs || !g_client) {
        send_tool_error(id, "CloudWatch Logs client is not configured");
        return;
    }
    json = glue_get_job_run_logs(g_client, g_logs, run_id, job, max_lines, grep, g_concurrency, err, sizeof(err));
    if (!json) {
        send_tool_error(id, err[0] ? err : "CloudWatch Logs request failed");
        return;
    }
    send_tool_json(id, json);
    free(json);
}

void tools_handle_call(const char *id, const JsonValue *params) {
    const char *name;
    if (!params) {
        json_rpc_send_error(id, JSONRPC_ERR_INVALID_PARAMS, "Missing params", NULL);
        return;
    }
    name = json_string_value(json_object_get(params, "name"));
    if (!name) {
        json_rpc_send_error(id, JSONRPC_ERR_INVALID_PARAMS, "Missing tool name", NULL);
        return;
    }
    if (strcmp(name, TOOL_FAILED_JOBS) == 0) {
        call_failed_jobs(id, json_object_get(params, "arguments"));
        return;
    }
    if (strcmp(name, TOOL_JOB_RUNS) == 0) {
        call_job_runs(id, json_object_get(params, "arguments"));
        return;
    }
    if (strcmp(name, TOOL_SFN_FAILED) == 0) {
        call_sfn_failed(id, json_object_get(params, "arguments"));
        return;
    }
    if (strcmp(name, TOOL_RUN_LOGS) == 0) {
        call_run_logs(id, json_object_get(params, "arguments"));
        return;
    }
    json_rpc_send_error(id, JSONRPC_ERR_METHOD_NOT_FOUND, "Unknown tool name", NULL);
}
