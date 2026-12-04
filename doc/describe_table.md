# describe_table

`describe_table` returns the structure and a column-by-column profile of one table. It is available on the Snowflake and AWS Athena servers. Both return the same columns, so a client can read either one the same way.

## Input

| Argument | Type | Description |
|---|---|---|
| `table_name` | string | Snowflake: `TABLE`, `SCHEMA.TABLE` or `DATABASE.SCHEMA.TABLE`. Athena: `table`, `database.table` or `catalog.database.table`. |

Names are validated before they reach SQL. Identifiers are quoted, and values are escaped.

## Output

One row per column, in ordinal order. Every value is returned as text, except `is_unique` on Snowflake, which is a boolean.

| Column | Meaning |
|---|---|
| `ordinal` | Position of the column in the table. |
| `column_name` | Column name. |
| `column_type` | Data type as reported by the catalog. |
| `most_frequent_value` | The value that occurs most often. Ties go to the first value found. |
| `min_value` | Smallest non-NULL value. |
| `max_value` | Largest non-NULL value. |
| `null_percentage` | Share of rows that are NULL, from 0 to 100, rounded to 6 decimals. |
| `unique_count` | Number of distinct non-NULL values. |
| `num_values` | Number of non-NULL values. |
| `is_unique` | `true` when every non-NULL value is distinct (`unique_count` equals `num_values`). |
| `median_value` | Median of the non-NULL values. Only for numeric columns; NULL otherwise. |

Empty strings are ordinary values. A column that contains `""` can show `""` as its minimum or its most frequent value.

## Exactness

| Field | Snowflake | Athena |
|---|---|---|
| `most_frequent_value` | Exact (`MODE`) | Exact (`histogram`) |
| `unique_count` | Exact | Exact |
| `median_value` | Exact (`MEDIAN`) | Approximate (`approx_percentile`, t-digest) |

On Athena, `median_value` is computed as a DOUBLE, so very large integers can lose precision.

## Column types

- **Numeric** (`median_value` is filled):
  - Snowflake: `NUMBER`, `FLOAT`.
  - Athena: `tinyint`, `smallint`, `integer`, `bigint`, `real`, `double`, `decimal`.
- **Profiled, not numeric**: dates, timestamps, strings and booleans get the mode, min, max and distinct count, and a NULL median.
- **Not profiled**: Snowflake `VARIANT`, `OBJECT`, `ARRAY`, `MAP`, `GEOGRAPHY`, `GEOMETRY`, `VECTOR`. Athena `array`, `map`, `row`, `json`, `varbinary`. These get only `null_percentage` and `num_values`; the other fields are NULL.

## How each server runs it

**Snowflake**
1. Reads the column list from `information_schema.columns`.
2. Runs one statement with one `UNION ALL` branch per column. Each branch uses `MODE`, `MIN`, `MAX`, `COUNT` and `COUNT(DISTINCT)`, and `MEDIAN` for numeric columns.

**Athena**
1. Reads the column list from `information_schema.columns`.
2. Runs one statement with one `UNION ALL` branch per column. Each branch scans the table once and uses `histogram()` for the distinct count and the most frequent value. `histogram()` works for every comparable type. `approx_most_frequent` is not used because Athena accepts only varchar for it.

On the 31M-row, 7-column table used for testing, the Athena per-column shape ran in about 5 s. One scan that computed every aggregate at once took about 8 s.

## Limits

- **Athena:** a query may not exceed 262,144 characters. The server refuses statements above 250,000 bytes, so very wide tables fail with a clear message. The metadata query returns at most 1,000 columns.
- **Athena memory:** `histogram()` keeps every distinct value of a column in memory. Columns with very high cardinality on very large tables can exceed the query memory limit.
- **Scan cost:** both servers scan the table. Each column is read again in its own branch. On Snowflake this uses warehouse credits; on Athena it uses scanned bytes. Run it on large tables only when needed.

## Example (Athena, sandbox)

```
describe_table("stg-dlk-sbx-cl-5-curated-db.basic_daily_sales")
```

| ordinal | column_name | column_type | most_frequent_value | min_value | max_value | null_percentage | unique_count | num_values | is_unique | median_value |
|---|---|---|---|---|---|---|---|---|---|---|
| 1 | calendar_day | date | 2023-11-24 | 2023-10-01 | 2024-01-01 | 0.0 | 91 | 12897 | false | null |
| 30 | net_sales_lc | double | 0.0 | -5.472E7 | 7.275E8 | 0.0 | 1364 | 12897 | false | 0.0 |

## Source

- Snowflake: `src/snowflake/db_snowflake_describe.c`
- Athena: `src/athena/db_athena_schema.c`
- Tool descriptions: `src/snowflake/main_snowflake.c` and `src/athena/main_athena.c`
