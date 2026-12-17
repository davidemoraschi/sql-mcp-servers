/*
 * sfn_internal.h - Step Functions execution records shared by sfn_*.c
 *
 * Line budget constraint: < 150 lines
 */

#ifndef SFN_INTERNAL_H
#define SFN_INTERNAL_H

#include <stdbool.h>
#include "aws_json.h"

#define SFN_MAX_GLUE_REFS 4

/* A Glue task that failed inside an execution (resourceType "glue"). */
typedef struct {
    char *state;         /* name of the state machine state that ran the task      */
    char *resource;      /* e.g. "startJobRun.sync"                                */
    char *error_code;    /* Step Functions error, e.g. "States.TaskFailed"         */
    char *job_name;      /* from the task cause, the Glue job run record           */
    char *run_id;
    char *run_state;
    char *error_message; /* the Glue job's ErrorMessage, or the raw cause text     */
    int attempt;
} SfnGlueRef;

typedef struct {
    char *arn, *name, *status;
    double started, stopped;      /* epoch seconds, stopped is 0 while running      */
    char *error, *cause;          /* terminal error of the execution (history)      */
    char *final_state;            /* last state entered before the execution ended  */
    char *history_err;            /* set when the history could not be read         */
    SfnGlueRef glue[SFN_MAX_GLUE_REFS];
    int nglue;
} SfnExec;

void sfn_exec_free(SfnExec *e);

/*
 * Read the newest events of an execution (GetExecutionHistory, newest first, no
 * payloads) and fill error, cause, final_state and glue[]. Thread-safe. On failure
 * history_err is set and the other fields stay empty.
 */
void sfn_fetch_history(const AwsJsonClient *client, SfnExec *e);

#endif /* SFN_INTERNAL_H */
