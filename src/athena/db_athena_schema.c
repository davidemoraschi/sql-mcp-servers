#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "athena_internal.h"
#include "sf_buf.h"

/* Athena rejects queries longer than 262144 characters; keep describe_table well below that. */
#define ATHENA_MAX_SQL_BYTES 250000
static void sqlstr(SfBuf *b, const char *s) {
    sf_buf_str(b, "'");
    for (; s && *s; s++) {
        if (*s == '\'')
            sf_buf_str(b, "''");
        else
            sf_buf_add(b, s, 1);
    }
    sf_buf_str(b, "'");
}
static bool parts(const char *n, char *schema, size_t sc, char *table, size_t tc) {
    if (!db_validate_identifier(n)) return false;
    const char *p = strrchr(n, '.');
    if (p) {
        size_t k = (size_t)(p - n);
        const char *q = NULL;
        for (const char *x = n; x < p; x++)
            if (*x == '.') q = x;
        if (q) {
            n = q + 1;
            k = (size_t)(p - n);
        }
        if (k >= sc) return false;
        memcpy(schema, n, k);
        schema[k] = 0;
        snprintf(table, tc, "%s", p + 1);
    } else {
        snprintf(schema, sc, "%s", athena_database());
        snprintf(table, tc, "%s", n);
    }
    return *schema && *table;
}
/* Types Athena cannot order, hash or histogram: only num_values is profiled. */
static bool no_profile(const char *t) {
    static const char *const types[] = { "array", "map", "row", "json", "varbinary" };
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
        if (strncmp(t, types[i], strlen(types[i])) == 0) return true;
    return false;
}
/* Numeric types get a median (approx_percentile needs DOUBLE input). */
static bool numeric_type(const char *t) {
    static const char *const types[] = { "tinyint", "smallint", "integer", "bigint", "real", "double", "decimal" };
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
        if (strncmp(t, types[i], strlen(types[i])) == 0) return true;
    return false;
}
static bool all_digits(const char *s) {
    if (!s || !*s) return false;
    for (; *s; s++) if (*s < '0' || *s > '9') return false;
    return true;
}
static void sqlident(SfBuf *b, const char *s) {
    sf_buf_str(b, "\"");
    for (; s && *s; s++) {
        if (*s == '"') sf_buf_str(b, "\"\"");
        else sf_buf_add(b, s, 1);
    }
    sf_buf_str(b, "\"");
}
/* One UNION ALL branch: a single scan of the table that profiles one column.
 * Exact distinct counts and most-frequent values come from histogram(), which
 * works for every comparable type (approx_most_frequent accepts only varchar). */
static void profile_branch(SfBuf *b, const char *schema, const char *table, int ordinal,
                           const char *name, const char *type) {
    bool full = !no_profile(type);
    bool numeric = full && numeric_type(type);
    sf_buf_printf(b, "SELECT %d AS ordinal, ", ordinal);
    sqlstr(b, name);
    sf_buf_str(b, " AS column_name, ");
    sqlstr(b, type);
    sf_buf_str(b, " AS column_type, ");
    sf_buf_str(b, full ? "CAST(element_at(map_keys(h), array_position(map_values(h), array_max(map_values(h)))) AS VARCHAR) AS most_frequent_value, "
                       : "CAST(NULL AS VARCHAR) AS most_frequent_value, ");
    sf_buf_str(b, full ? "CAST(mn AS VARCHAR) AS min_value, CAST(mx AS VARCHAR) AS max_value, "
                       : "CAST(NULL AS VARCHAR) AS min_value, CAST(NULL AS VARCHAR) AS max_value, ");
    sf_buf_str(b, "CAST(ROUND(100.0 * (total - nn) / NULLIF(total, 0), 6) AS VARCHAR) AS null_percentage, ");
    sf_buf_str(b, full ? "CAST(cardinality(h) AS VARCHAR) AS unique_count, CAST(nn AS VARCHAR) AS num_values, "
                         "CAST(cardinality(h) = nn AS VARCHAR) AS is_unique, "
                       : "CAST(NULL AS VARCHAR) AS unique_count, CAST(nn AS VARCHAR) AS num_values, CAST(NULL AS VARCHAR) AS is_unique, ");
    sf_buf_str(b, numeric ? "CAST(med AS VARCHAR) AS median_value FROM (SELECT count(*) AS total, count("
                          : "CAST(NULL AS VARCHAR) AS median_value FROM (SELECT count(*) AS total, count(");
    sqlident(b, name);
    sf_buf_str(b, ") AS nn");
    if (full) {
        sf_buf_str(b, ", histogram(");  sqlident(b, name); sf_buf_str(b, ") AS h, min(");
        sqlident(b, name); sf_buf_str(b, ") AS mn, max("); sqlident(b, name); sf_buf_str(b, ") AS mx");
    }
    if (numeric) {
        sf_buf_str(b, ", approx_percentile(CAST(");  sqlident(b, name); sf_buf_str(b, " AS DOUBLE), 0.5) AS med");
    }
    sf_buf_str(b, " FROM ");
    sqlident(b, schema);
    sf_buf_str(b, ".");
    sqlident(b, table);
    sf_buf_str(b, ")");
}

DbQueryResult db_describe_table(const char *n) {
    char schema[256], table[256];
    if (!parts(n, schema, sizeof(schema), table, sizeof(table)))
        return athena_fail("Invalid Athena table name; use table, database.table, or catalog.database.table");

    /* Step 1: column names, types and ordinals. */
    SfBuf q = {0};
    sf_buf_str(
        &q,
        "SELECT column_name, data_type, ordinal_position FROM information_schema.columns WHERE table_schema = ");
    sqlstr(&q, schema);
    sf_buf_str(&q, " AND table_name = ");
    sqlstr(&q, table);
    sf_buf_str(&q, " ORDER BY ordinal_position");
    char *s = sf_buf_take(&q);
    if (!s) return athena_fail("Out of memory");
    DbQueryResult meta = athena_run(s);
    free(s);
    if (!meta.success) return meta;
    JsonValue *cols = meta.json_structured ? json_parse(meta.json_structured) : NULL;
    if (!cols || cols->type != JSON_ARRAY) {
        json_free(cols);
        db_free_result(&meta);
        return athena_fail("Could not read column metadata");
    }
    size_t ncols = cols->u.array.count;
    if (ncols == 0) {
        json_free(cols);
        db_free_result(&meta);
        return athena_fail("Table not found, or it has no columns you can access");
    }

    /* Step 2: one UNION ALL branch per column, ordered by ordinal. */
    SfBuf b = {0};
    for (size_t i = 0; i < ncols; i++) {
        const JsonValue *row = cols->u.array.items[i];
        const char *name = json_string_value(json_object_get(row, "column_name"));
        const char *type = json_string_value(json_object_get(row, "data_type"));
        const char *ord = json_string_value(json_object_get(row, "ordinal_position"));
        if (!name || !*name) continue;
        int ordinal = all_digits(ord) ? atoi(ord) : (int)(i + 1);
        if (b.len) sf_buf_str(&b, " UNION ALL ");
        profile_branch(&b, schema, table, ordinal, name, type ? type : "");
    }
    json_free(cols);
    db_free_result(&meta);
    if (b.len == 0) {
        sf_buf_free(&b);
        return athena_fail("Column metadata returned no usable column names");
    }
    sf_buf_str(&b, " ORDER BY ordinal");
    char *sql = sf_buf_take(&b);
    if (!sql) return athena_fail("Out of memory");
    if (strlen(sql) > ATHENA_MAX_SQL_BYTES) {
        free(sql);
        return athena_fail("Table has too many columns to profile in one query; describe a narrower table");
    }
    DbQueryResult r = athena_run(sql);
    free(sql);
    return r;
}
DbQueryResult db_list_tables(void) {
    SfBuf q = {0};
    sf_buf_str(
        &q,
        "SELECT table_catalog, table_schema, table_name, table_type FROM information_schema.tables WHERE table_schema = ");
    sqlstr(&q, athena_database());
    sf_buf_str(&q, " ORDER BY table_name");
    char *s = sf_buf_take(&q);
    DbQueryResult r = s ? athena_run(s) : athena_fail("Out of memory");
    free(s);
    return r;
}
static DbQueryResult text_result(const char *md, const char *json) {
    DbQueryResult r;
    memset(&r, 0, sizeof(r));
    r.markdown_table = (char *)malloc(strlen(md) + 1);
    r.json_structured = (char *)malloc(strlen(json) + 1);
    if (r.markdown_table) strcpy(r.markdown_table, md);
    if (r.json_structured) strcpy(r.json_structured, json);
    r.success = r.markdown_table && r.json_structured;
    if (!r.success) {
        db_free_result(&r);
        return athena_fail("Out of memory");
    }
    return r;
}
DbQueryResult db_infer_relationships(void) {
    return text_result("Athena/Glue catalogs do not expose primary-key or foreign-key constraints.",
                       "{\"relationships\":[],\"engine\":\"athena\"}");
}
DbQueryResult db_generate_erd_plantuml(void) {
    return text_result(
        "@startuml\ntitle AWS Athena schema\nnote \"Athena/Glue does not expose relational key constraints; use describe_table and list_tables for schema metadata.\" as N1\n@enduml",
        "{\"format\":\"plantuml\",\"relationships\":[]}");
}
DbQueryResult db_check_health(void) {
    return athena_run("SELECT current_catalog AS catalog, current_schema AS database, current_user AS user");
}
