#ifndef AWS_CREDENTIALS_H
#define AWS_CREDENTIALS_H
#include <stdbool.h>
#include <stddef.h>
/* expires_ms: expiry in Unix milliseconds for temporary credentials, 0 when unknown (static keys). */
typedef struct { char *access_key, *secret_key, *session_token; long long expires_ms; } AwsCredentials;
bool aws_credentials_load(const char *profile, AwsCredentials *out, char *err, size_t err_size);
void aws_credentials_free(AwsCredentials *creds);
#endif
