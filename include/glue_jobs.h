/*
 * glue_jobs.h - AWS Glue job monitoring operations
 *
 * Line budget constraint: < 150 lines
 */

#ifndef GLUE_JOBS_H
#define GLUE_JOBS_H

#include <stddef.h>
#include "aws_json.h"

#define GLUE_DEFAULT_WINDOW_HOURS 24
#define GLUE_MAX_WINDOW_HOURS 2160 /* Glue keeps job run history for 90 days */

/*
 * Find the Glue jobs that had at least one failed run (FAILED, ERROR or TIMEOUT)
 * during the last `hours` hours. Job runs are fetched in parallel on up to
 * `concurrency` threads.
 *
 * Returns a malloc'd JSON object (jobs sorted by most recent failure first), or
 * NULL with a message in err when the jobs could not be listed at all. Jobs whose
 * runs could not be read are reported inside the result under "errors".
 */
char *glue_list_failed_jobs(AwsJsonClient *client, int hours, int concurrency, char *err, size_t err_size);

#define GLUE_DEFAULT_MAX_RUNS 50
#define GLUE_MAX_MAX_RUNS 500

/*
 * Run history of one job: runs that started in the last `hours` hours, newest
 * first, at most `max_runs`, with a count per run state. Returns a malloc'd JSON
 * object, or NULL with a message in err (for example EntityNotFoundException when
 * the job does not exist).
 */
char *glue_get_job_runs(AwsJsonClient *client, const char *job_name, int hours, int max_runs, char *err, size_t err_size);

#endif /* GLUE_JOBS_H */
