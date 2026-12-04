/*
 * db_snowflake_describe.c - describe_table for Snowflake: column metadata plus a
 * per-column profile (most frequent value, min, max, null percentage, unique
 * count, non-null count, uniqueness).
 *
 * Step 1 reads ordinal, name and type from information_schema.columns.
 * Step 2 profiles every column in one UNION ALL statement (one branch per
 * column) using MODE/MIN/MAX/COUNT/COUNT(DISTINCT). null_percentage and
 * unique_count match SNOWFLAKE.CORE.NULL_PERCENT and SNOWFLAKE.CORE.UNIQUE_COUNT
 * but are computed in plain SQL, which accepts every column type.
 *
 * Output columns: ordinal, column_name, column_type, most_frequent_value,
 * min_value, max_value, null_percentage, unique_count, num_values, is_unique,
 * median_value (exact MEDIAN for NUMBER and FLOAT columns, NULL otherwise).
 *
 * Line budget constraint: < 450 lines
 */
#ifndef _CRT_SECURE_NO_WARNINGS
  #define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "db_snowflake_internal.h"

#define SF_NAME_MAX 257   /* one identifier part, validated to <= 256 chars overall */

/* Append s as a Snowflake single-quoted string literal ('' and \\ escaped). */
static void sql_string(SfBuf *b, const char *s) {
    sf_buf_str(b, "'");
    for (; *s; s++) {
        if (*s == '\'') sf_buf_str(b, "''");
        else if (*s == '\\') sf_buf_str(b, "\\\\");
        else sf_buf_add(b, s, 1);
    }
    sf_buf_str(b, "'");
}

/* Append s as a double-quoted identifier ("" escaped), keeping its exact case. */
static void sql_ident(SfBuf *b, const char *s) {
    sf_buf_str(b, "\"");
    for (; *s; s++) {
        if (*s == '"') sf_buf_str(b, "\"\"");
        else sf_buf_add(b, s, 1);
    }
    sf_buf_str(b, "\"");
}

/* Split a validated DB.SCHEMA.TABLE / SCHEMA.TABLE / TABLE name into upper-case
 * parts. Missing leading parts are left empty. */
static void split_name(const char *name, char db[SF_NAME_MAX], char schema[SF_NAME_MAX], char table[SF_NAME_MAX]) {
    char parts[3][SF_NAME_MAX];
    int count = 0;
    size_t len = 0;
    memset(parts, 0, sizeof(parts));
    for (const char *p = name; ; p++) {
        if (*p == '.' || *p == '\0') {
            parts[count][len] = '\0';
            count++;
            len = 0;
            if (*p == '\0' || count == 3) break;
        } else if (len + 1 < SF_NAME_MAX) {
            parts[count][len++] = (char)toupper((unsigned char)*p);
        }
    }
    db[0] = schema[0] = table[0] = '\0';
    snprintf(table, SF_NAME_MAX, "%s", parts[count - 1]);
    if (count >= 2) snprintf(schema, SF_NAME_MAX, "%s", parts[count - 2]);
    if (count == 3) snprintf(db, SF_NAME_MAX, "%s", parts[0]);
}

/* Numeric columns get an exact median (MEDIAN is defined for NUMBER and FLOAT only). */
static bool numeric_type(const char *type) {
    return strncmp(type, "NUMBER", 6) == 0 || strncmp(type, "FLOAT", 5) == 0;
}

/* Semi-structured and spatial types reject MODE/MIN/MAX; profile them as NULL. */
static bool no_min_max(const char *type) {
    static const char *const types[] = { "VARIANT", "OBJECT", "ARRAY", "MAP", "GEOGRAPHY", "GEOMETRY", "VECTOR" };
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (strncmp(type, types[i], strlen(types[i])) == 0) return true;
    }
    return false;
}

static bool all_digits(const char *s) {
    if (!*s) return false;
    for (; *s; s++) if (!isdigit((unsigned char)*s)) return false;
    return true;
}

/* Step 1: ordinal, column_name, column_type for the table. */
static char *columns_sql(const char *db, const char *schema, const char *table) {
    SfBuf b = {NULL, 0, 0, false};
    sf_buf_str(&b, "SELECT ordinal_position AS ordinal, column_name, data_type AS column_type FROM ");
    if (db[0]) { sf_buf_str(&b, db); sf_buf_str(&b, "."); }
    sf_buf_str(&b, "information_schema.columns WHERE table_schema = ");
    if (schema[0]) sql_string(&b, schema);
    else sf_buf_str(&b, "CURRENT_SCHEMA()");
    sf_buf_str(&b, " AND table_name = ");
    sql_string(&b, table);
    sf_buf_str(&b, " ORDER BY ordinal_position");
    return sf_buf_take(&b);
}

/* One UNION ALL branch profiling a single column of path. */
static void profile_branch(SfBuf *b, const char *path, const char *ordinal, const char *name, const char *type) {
    sf_buf_str(b, "SELECT ");
    sf_buf_str(b, ordinal);
    sf_buf_str(b, " AS ordinal, ");
    sql_string(b, name);
    sf_buf_str(b, " AS column_name, ");
    sql_string(b, type);
    sf_buf_str(b, " AS column_type, most_frequent_value, min_value, max_value, null_percentage, unique_count, "
                  "num_values, unique_count = num_values AS is_unique, median_value FROM (SELECT ");
    if (no_min_max(type)) {
        sf_buf_str(b, "CAST(NULL AS VARCHAR) AS most_frequent_value, CAST(NULL AS VARCHAR) AS min_value, "
                      "CAST(NULL AS VARCHAR) AS max_value, ");
    } else {
        sf_buf_str(b, "TO_VARCHAR(MODE(");  sql_ident(b, name); sf_buf_str(b, ")) AS most_frequent_value, ");
        sf_buf_str(b, "TO_VARCHAR(MIN(");   sql_ident(b, name); sf_buf_str(b, ")) AS min_value, ");
        sf_buf_str(b, "TO_VARCHAR(MAX(");   sql_ident(b, name); sf_buf_str(b, ")) AS max_value, ");
    }
    /* Same results as SNOWFLAKE.CORE.NULL_PERCENT (0-100 scale) and
     * SNOWFLAKE.CORE.UNIQUE_COUNT (distinct non-NULL values), but plain SQL works
     * for every column type (the DMFs reject BOOLEAN) and reads the table once. */
    sf_buf_str(b, "ROUND(100 * DIV0(COUNT(*) - COUNT(");
    sql_ident(b, name);
    sf_buf_str(b, "), COUNT(*)), 6) AS null_percentage, ");
    sf_buf_str(b, "COUNT(DISTINCT ");
    sql_ident(b, name);
    sf_buf_str(b, ") AS unique_count, ");
    sf_buf_str(b, "COUNT(");
    sql_ident(b, name);
    sf_buf_str(b, ") AS num_values, ");
    if (numeric_type(type)) {
        sf_buf_str(b, "TO_VARCHAR(MEDIAN(");
        sql_ident(b, name);
        sf_buf_str(b, ")) AS median_value");
    } else {
        sf_buf_str(b, "CAST(NULL AS VARCHAR) AS median_value");
    }
    sf_buf_printf(b, " FROM %s)", path);
}

DbQueryResult db_describe_table(const char *table_name) {
    char db[SF_NAME_MAX], schema[SF_NAME_MAX], table[SF_NAME_MAX];
    if (!g_ready) return sf_fail("Snowflake connection not configured");
    if (!table_name || strlen(table_name) > 256 || !db_validate_identifier(table_name))
        return sf_fail("Invalid table identifier");
    split_name(table_name, db, schema, table);

    /* Step 1: column metadata. */
    char *sql = columns_sql(db, schema, table);
    if (!sql) return sf_fail("Out of memory");
    SfQueryResult cols = sf_session_query(sql);
    free(sql);
    if (!cols.success) {
        DbQueryResult r = sf_fail(cols.error_message ? cols.error_message : "Could not read column metadata");
        sf_query_free(&cols);
        return r;
    }
    size_t n = sf_row_count(&cols);
    if (n == 0 || cols.more_chunks) {
        char msg[400];
        snprintf(msg, sizeof(msg), n == 0 ? "Table %s not found, or it has no columns you can access"
                                          : "Table %s has too many columns to profile in one call", table_name);
        sf_query_free(&cols);
        return sf_fail(msg);
    }

    /* Step 2: one statement profiling every column, ordered by ordinal. */
    SfBuf b = {NULL, 0, 0, false};
    for (size_t r = 0; r < n; r++) {
        char num_ord[40], num_name[40], num_type[40], ord_text[24];
        bool null_ord, null_name, null_type;
        const char *ord = sf_cell_text(sf_rowset_cell(&cols, r, 0), num_ord, sizeof(num_ord), &null_ord);
        const char *name = sf_cell_text(sf_rowset_cell(&cols, r, 1), num_name, sizeof(num_name), &null_name);
        const char *type = sf_cell_text(sf_rowset_cell(&cols, r, 2), num_type, sizeof(num_type), &null_type);
        if (null_name || !*name) continue;
        if (null_ord || !all_digits(ord)) {
            snprintf(ord_text, sizeof(ord_text), "%lu", (unsigned long)(r + 1));
            ord = ord_text;
        }
        if (b.len) sf_buf_str(&b, " UNION ALL ");
        profile_branch(&b, table_name, ord, name, null_type ? "" : type);
    }
    sf_query_free(&cols);
    if (b.len == 0) {
        sf_buf_free(&b);
        return sf_fail("Column metadata returned no usable column names");
    }
    sf_buf_str(&b, " ORDER BY ordinal");
    sql = sf_buf_take(&b);
    if (!sql) return sf_fail("Out of memory");
    DbQueryResult res = sf_run(sql);
    free(sql);
    return res;
}
