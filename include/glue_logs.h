/*
 * glue_logs.h - CloudWatch logs of a Glue job run
 *
 * Line budget constraint: < 150 lines
 */

#ifndef GLUE_LOGS_H
#define GLUE_LOGS_H

#include <stddef.h>
#include "aws_json.h"

#define GLUE_LOGS_DEFAULT_LINES 150
#define GLUE_LOGS_MAX_LINES 1000
#define GLUE_LOGS_MAX_GREP 128

/*
 * Read the driver logs of one Glue job run from CloudWatch Logs: the last
 * `max_lines` lines of the error, output and (when continuous logging is on)
 * logs-v2 groups. `grep` (may be NULL) keeps only lines containing one of its
 * case-insensitive terms, separated by '|', for example "error|exception|traceback".
 * When `job_name` is given, the run's state, error message and log group are read
 * with GetJobRun too, and a custom log group is honoured.
 *
 * `glue` is used only when job_name is given. Returns a malloc'd JSON object, or
 * NULL with a message in err when no log group could be read at all.
 */
char *glue_get_job_run_logs(AwsJsonClient *glue, AwsJsonClient *logs, const char *job_run_id, const char *job_name,
                            int max_lines, const char *grep, int concurrency, char *err, size_t err_size);

#endif /* GLUE_LOGS_H */
