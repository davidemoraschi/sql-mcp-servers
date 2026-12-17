/*
 * aws_json.c - SigV4-signed AWS JSON 1.x RPC client
 *
 * Line budget constraint: < 250 lines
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
#ifdef _WIN32
#include <windows.h>
#endif
#include "aws_json.h"
#include "aws_sigv4.h"
#include "sf_http.h"

/* Reload credentials this long before they expire. */
#define AWS_JSON_CREDS_MARGIN_MS (5LL * 60 * 1000)
#define AWS_JSON_MAX_ATTEMPTS 5
#define AWS_JSON_BACKOFF_MS 200

void aws_sleep_ms(int ms) {
    if (ms <= 0) return;
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec t;
    t.tv_sec = ms / 1000;
    t.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&t, NULL);
#endif
}

static char *dupstr(const char *s) {
    size_t n;
    char *p;
    if (!s || !*s) return NULL;
    n = strlen(s) + 1;
    p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

bool aws_json_open(AwsJsonClient *c, const char *service, const char *target_prefix, const char *content_type,
                   const char *region, const char *profile, int timeout_ms, char *err, size_t cap) {
    size_t n;
    memset(c, 0, sizeof(*c));
    if (!region || !*region) {
        snprintf(err, cap, "An AWS region is required (set AWS_REGION or AWS_DEFAULT_REGION)");
        return false;
    }
    for (n = 0; region[n]; n++) {
        char ch = region[n];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-') || n >= 32) {
            snprintf(err, cap, "Invalid AWS region '%s': expected a name such as eu-west-1", region);
            return false;
        }
    }
    c->service = service;
    c->target_prefix = target_prefix;
    c->content_type = content_type;
    c->timeout_ms = timeout_ms > 0 ? timeout_ms : 30000;
    c->region = dupstr(region);
    c->profile = dupstr(profile);
    n = strlen(service) + strlen(region) + 32;
    c->host = (char *)malloc(n);
    if (c->host) snprintf(c->host, n, "%s.%s.amazonaws.com", service, region);
    if (!c->region || !c->host || (profile && *profile && !c->profile)) {
        snprintf(err, cap, "Out of memory");
        aws_json_close(c);
        return false;
    }
    return true;
}

void aws_json_close(AwsJsonClient *c) {
    if (!c) return;
    free(c->region);
    free(c->host);
    free(c->profile);
    aws_credentials_free(&c->creds);
    memset(c, 0, sizeof(*c));
}

static bool creds_expiring(const AwsCredentials *k) {
    long long now_ms;
    if (k->expires_ms <= 0) return false;
    now_ms = (long long)time(NULL) * 1000LL;
    return now_ms + AWS_JSON_CREDS_MARGIN_MS >= k->expires_ms;
}

bool aws_json_refresh(AwsJsonClient *c, char *err, size_t cap) {
    if (c->creds_loaded && !creds_expiring(&c->creds)) return true;
    aws_credentials_free(&c->creds);
    c->creds_loaded = false;
    if (!aws_credentials_load(c->profile, &c->creds, err, cap)) return false;
    c->creds_loaded = true;
    return true;
}

/* Error type without its namespace: "com.amazonaws.glue#EntityNotFoundException" -> "EntityNotFoundException". */
static const char *short_type(const char *t) {
    const char *h;
    if (!t) return NULL;
    h = strrchr(t, '#');
    return h ? h + 1 : t;
}

static bool is_throttle(int status, const char *type) {
    if (status == 429 || status >= 500) return true;
    return type && (strstr(type, "Throttl") || strstr(type, "TooManyRequests") || strstr(type, "RequestLimitExceeded") ||
                    strstr(type, "ServiceUnavailable"));
}

/* One signed request. *retry is set when trying again may succeed. */
static JsonValue *call_once(const AwsJsonClient *c, const char *operation, const char *body, char *err, size_t cap,
                            bool *retry) {
    char target[192], *headers = NULL;
    SfHttpRequest rq;
    SfHttpResponse res;
    JsonValue *root;
    bool sent;
    *retry = false;
    snprintf(target, sizeof(target), "%s.%s", c->target_prefix, operation);
    if (!aws_sigv4_headers(&c->creds, c->region, c->service, c->host, target, c->content_type, body, &headers, err,
                           cap))
        return NULL;
    memset(&rq, 0, sizeof(rq));
    rq.method = "POST";
    rq.host = c->host;
    rq.path_and_query = "/";
    rq.json_body = body;
    rq.content_type = c->content_type;
    rq.auth_header = headers;
    rq.timeout_ms = c->timeout_ms;
    sent = sf_http_request(&rq, &res);
    free(headers);
    if (!sent) {
        snprintf(err, cap, "%s HTTPS request failed: %s", c->service, res.error ? res.error : "transport error");
        sf_http_free_response(&res);
        *retry = true;
        return NULL;
    }
    root = res.body ? json_parse(res.body) : NULL;
    if (res.status < 200 || res.status >= 300) {
        const char *m = root ? json_string_value(json_object_get(root, "Message")) : NULL;
        const char *t;
        if (!m && root) m = json_string_value(json_object_get(root, "message"));
        t = short_type(root ? json_string_value(json_object_get(root, "__type")) : NULL);
        *retry = is_throttle(res.status, t);
        snprintf(err, cap, "%s HTTP %d%s%s: %s", c->service, res.status, t ? " " : "", t ? t : "",
                 m ? m : "request failed");
        json_free(root);
        sf_http_free_response(&res);
        return NULL;
    }
    sf_http_free_response(&res);
    if (!root) snprintf(err, cap, "%s returned invalid JSON", c->service);
    return root;
}

JsonValue *aws_json_call(const AwsJsonClient *c, const char *operation, const char *body, char *err, size_t cap) {
    int attempt;
    if (!c->creds_loaded) {
        snprintf(err, cap, "AWS credentials are not loaded");
        return NULL;
    }
    for (attempt = 0;; attempt++) {
        bool retry = false;
        JsonValue *root = call_once(c, operation, body, err, cap, &retry);
        if (root || !retry || attempt + 1 >= AWS_JSON_MAX_ATTEMPTS) return root;
        /* Exponential backoff with jitter so parallel callers do not retry in lockstep. */
        aws_sleep_ms((AWS_JSON_BACKOFF_MS << attempt) + rand() % 150);
    }
}
