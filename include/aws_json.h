/*
 * aws_json.h - SigV4-signed AWS JSON 1.x RPC client (Glue, Step Functions, ...)
 *
 * Every operation is a POST to https://<service>.<region>.amazonaws.com/ with an
 * X-Amz-Target header. Built on aws_credentials/aws_sigv4 and sf_http.
 *
 * Threading: aws_json_call() only reads the client, so any number of threads may
 * call it at once. aws_json_open/close/refresh must run on one thread, while no
 * call is in flight.
 *
 * Line budget constraint: < 150 lines
 */

#ifndef AWS_JSON_H
#define AWS_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include "aws_credentials.h"
#include "json_rpc.h"

typedef struct {
    char *region;
    char *host;                 /* <service>.<region>.amazonaws.com             */
    char *profile;              /* AWS profile name, NULL = AWS_PROFILE/default */
    const char *service;        /* SigV4 signing name and host label, "glue"    */
    const char *target_prefix;  /* X-Amz-Target prefix, "AWSGlue"               */
    const char *content_type;   /* "application/x-amz-json-1.1"                 */
    AwsCredentials creds;
    bool creds_loaded;
    int timeout_ms;             /* per HTTP request                             */
    volatile long long cooldown_ms; /* monotonic time until which calls pause after rate limiting */
    int min_interval_ms;        /* pacing: minimum gap between requests of all threads, 0 = unpaced */
    volatile long long next_slot_ms; /* monotonic time of the next free request slot            */
} AwsJsonClient;

/* Prepare a client. Does not touch credentials, so it is instant and never opens a browser. */
bool aws_json_open(AwsJsonClient *c, const char *service, const char *target_prefix,
                   const char *content_type, const char *region, const char *profile,
                   int timeout_ms, char *err, size_t err_size);
void aws_json_close(AwsJsonClient *c);

/* Cap the request rate of this client across all threads (0 = unlimited). Set before the first call. */
void aws_json_set_max_rps(AwsJsonClient *c, int requests_per_second);

/* Load credentials on first use and reload them shortly before they expire
 * (an SSO profile reuses its cached token, so a browser only opens when that is stale too). */
bool aws_json_refresh(AwsJsonClient *c, char *err, size_t err_size);

/*
 * Call one operation with a JSON body. Returns the parsed response, or NULL with
 * a message in err. Throttling (up to 10 attempts, with a cooldown shared by all
 * threads), 5xx responses and transport failures (5 attempts) are retried with
 * exponential backoff before giving up. Free the result with json_free().
 */
JsonValue *aws_json_call(const AwsJsonClient *c, const char *operation, const char *body,
                         char *err, size_t err_size);

void aws_sleep_ms(int ms);

#endif /* AWS_JSON_H */
