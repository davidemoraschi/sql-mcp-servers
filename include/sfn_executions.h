/*
 * sfn_executions.h - AWS Step Functions failure monitoring
 *
 * Line budget constraint: < 150 lines
 */

#ifndef SFN_EXECUTIONS_H
#define SFN_EXECUTIONS_H

#include <stddef.h>
#include "aws_json.h"

#define SFN_DEFAULT_DETAIL_LIMIT 3
#define SFN_MAX_DETAIL_LIMIT 20

/*
 * Find the Standard state machines with at least one execution that ended FAILED
 * or TIMED_OUT in the last `hours` hours. For the newest `detail_limit` such
 * executions of each machine, read the failing state, the error and cause, and the
 * Glue jobs that failed inside it (job name, run id and the Glue error message).
 * Work runs on up to `concurrency` threads.
 *
 * Returns a malloc'd JSON object, or NULL with a message in err when the state
 * machines could not be listed. Machines that could not be read are reported
 * under "errors". Express state machines are skipped (they have no execution list).
 */
char *sfn_list_failed_executions(AwsJsonClient *client, int hours, int detail_limit, int concurrency, char *err,
                                 size_t err_size);

#endif /* SFN_EXECUTIONS_H */
