/*
 * db_snowflake_temporal.c - ISO 8601 / RFC 3339 text for Snowflake date and time cells
 *
 * The v1 JSON result format sends temporal values in Snowflake's internal form:
 *   DATE           "20790"                         days since 1970-01-01
 *   TIME           "52205.123000000"               seconds since midnight
 *   TIMESTAMP_NTZ  "1764772205.123000000"          wall-clock seconds, no zone
 *   TIMESTAMP_LTZ  "1764772205.123000000"          UTC epoch seconds
 *   TIMESTAMP_TZ   "1764772205.123000000 1500"     UTC epoch seconds, then
 *                                                  offset minutes + 1440
 * They are rewritten as:
 *   DATE           2026-12-03
 *   TIME           14:30:05.123
 *   TIMESTAMP_NTZ  2026-12-03T14:30:05.123         (no offset: none was stored)
 *   TIMESTAMP_LTZ  2026-12-03T14:30:05.123Z        (the instant, in UTC)
 *   TIMESTAMP_TZ   2026-12-03T15:30:05.123+01:00   (local time, stored offset)
 * Trailing zero fraction digits are dropped. A value that does not parse is
 * returned unchanged, so an unexpected format never loses data.
 */

#ifndef _CRT_SECURE_NO_WARNINGS
  #define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "db_snowflake_internal.h"

typedef enum { T_NONE, T_DATE, T_TIME, T_NTZ, T_LTZ, T_TZ } TemporalKind;

static bool type_is(const char *t, const char *want) {
    while (*t && *want && tolower((unsigned char)*t) == *want) { t++; want++; }
    return !*t && !*want;
}

static TemporalKind column_kind(const SfQueryResult *q, size_t col) {
    if (!q || !q->rowtype || q->rowtype->type != JSON_ARRAY || col >= q->rowtype->u.array.count) return T_NONE;
    const char *t = json_string_value(json_object_get(q->rowtype->u.array.items[col], "type"));
    if (!t) return T_NONE;
    if (type_is(t, "date")) return T_DATE;
    if (type_is(t, "time")) return T_TIME;
    if (type_is(t, "timestamp_ntz")) return T_NTZ;
    if (type_is(t, "timestamp_ltz")) return T_LTZ;
    if (type_is(t, "timestamp_tz")) return T_TZ;
    return T_NONE;
}

/* Parse "[-]digits[.digits]" into floor seconds and nanoseconds (0..999999999).
 * *end receives the first unparsed character. */
static bool parse_seconds(const char *s, long long *secs, long *nanos, const char **end) {
    bool neg = false;
    long long ip = 0;
    long frac = 0;
    int nd = 0, fd = 0;
    if (*s == '-') { neg = true; s++; }
    while (isdigit((unsigned char)*s)) {
        if (ip > 922337203685477LL) return false; /* keeps later arithmetic inside int64 */
        ip = ip * 10 + (*s++ - '0');
        nd++;
    }
    if (*s == '.') {
        s++;
        while (isdigit((unsigned char)*s)) {
            if (fd < 9) { frac = frac * 10 + (*s - '0'); fd++; }
            s++;
        }
    }
    if (nd == 0) return false;
    while (fd < 9) { frac *= 10; fd++; }
    if (neg) {
        ip = -ip;
        if (frac > 0) { ip -= 1; frac = 1000000000L - frac; }
    }
    *secs = ip; *nanos = frac; *end = s;
    return true;
}

/* Days since 1970-01-01 to a proleptic Gregorian date (H. Hinnant's algorithm). */
static void civil_from_days(long long z, long long *y, unsigned *m, unsigned *d) {
    z += 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (long long)yoe + era * 400 + (*m <= 2);
}

static long long floor_div(long long a, long long b) {
    long long q = a / b;
    return (a % b != 0 && (a < 0) != (b < 0)) ? q - 1 : q;
}

static size_t put_date(char *out, size_t cap, long long days) {
    long long y; unsigned m, d;
    civil_from_days(days, &y, &m, &d);
    int n = (y >= 0 && y <= 9999) ? snprintf(out, cap, "%04lld-%02u-%02u", y, m, d)
                                  : snprintf(out, cap, "%+05lld-%02u-%02u", y, m, d);
    return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
}

/* "HH:MM:SS[.fff]" with trailing zero fraction digits removed. */
static size_t put_time(char *out, size_t cap, long long sod, long nanos) {
    int n = snprintf(out, cap, "%02lld:%02lld:%02lld", sod / 3600, (sod / 60) % 60, sod % 60);
    if (n <= 0 || (size_t)n >= cap) return 0;
    if (nanos > 0) {
        char f[16];
        int k = 9;
        snprintf(f, sizeof(f), "%09ld", nanos);
        while (k > 0 && f[k - 1] == '0') k--;
        f[k] = '\0';
        int m = snprintf(out + n, cap - (size_t)n, ".%s", f);
        if (m <= 0 || (size_t)(n + m) >= cap) return 0;
        n += m;
    }
    return (size_t)n;
}

static size_t put_timestamp(char *out, size_t cap, long long secs, long nanos) {
    long long days = floor_div(secs, 86400);
    size_t n = put_date(out, cap, days);
    if (!n || n + 1 >= cap) return 0;
    out[n++] = 'T';
    size_t t = put_time(out + n, cap - n, secs - days * 86400, nanos);
    return t ? n + t : 0;
}

static const char *format_temporal(TemporalKind k, const char *raw, char *out, size_t cap) {
    long long secs; long nanos; const char *end;
    size_t n = 0;
    if (!parse_seconds(raw, &secs, &nanos, &end)) return raw;
    switch (k) {
    case T_DATE:
        if (*end) return raw;
        n = put_date(out, cap, secs);
        break;
    case T_TIME:
        if (*end || secs < 0 || secs >= 86400) return raw;
        n = put_time(out, cap, secs, nanos);
        break;
    case T_NTZ:
        if (*end) return raw;
        n = put_timestamp(out, cap, secs, nanos);
        break;
    case T_LTZ:
        if (*end) return raw;
        n = put_timestamp(out, cap, secs, nanos);
        if (n && n + 1 < cap) { out[n++] = 'Z'; out[n] = '\0'; } else n = 0;
        break;
    case T_TZ: {
        if (*end != ' ') return raw;
        char *tz_end;
        long code = strtol(end + 1, &tz_end, 10);
        if (*tz_end || code < 0 || code > 2880) return raw;
        long off = code - 1440;                       /* minutes east of UTC */
        n = put_timestamp(out, cap, secs + (long long)off * 60, nanos);
        long a = off < 0 ? -off : off;
        int m = n ? snprintf(out + n, cap - n, "%c%02ld:%02ld", off < 0 ? '-' : '+', a / 60, a % 60) : 0;
        n = (m > 0 && n + (size_t)m < cap) ? n + (size_t)m : 0;
        break;
    }
    default:
        return raw;
    }
    return n ? out : raw;
}

const char *sf_cell_value(const SfQueryResult *q, size_t col, const JsonValue *v,
                          char *buf, size_t cap, bool *is_null) {
    const char *t = sf_cell_text(v, buf, cap, is_null);
    if (*is_null || !v || v->type != JSON_STRING) return t;
    TemporalKind k = column_kind(q, col);
    return k == T_NONE ? t : format_temporal(k, t, buf, cap);
}
