# C API Reference

Include `"sqlift.h"` to access the complete API. All functions use `extern "C"`
linkage. Data interchange is JSON strings -- callers must free returned strings
with `sqlift_free()`.

For the Go API, see [Go API Reference](reference-go.md). For conceptual
background, see [Guide](guide.md).

## Version macros

```c
#define SQLIFT_VERSION       "0.21.0"
#define SQLIFT_VERSION_MAJOR 0
#define SQLIFT_VERSION_MINOR 21
#define SQLIFT_VERSION_PATCH 0
```

---

## Error codes

All functions report errors via an `int* err_type` output parameter. On
success, `*err_type` is set to `SQLIFT_OK`. On failure, it is set to one of:

```c
enum sqlift_error_type {
    SQLIFT_OK                    = 0,
    SQLIFT_ERROR                 = 1,
    SQLIFT_PARSE_ERROR           = 2,
    SQLIFT_EXTRACT_ERROR         = 3,
    SQLIFT_DIFF_ERROR            = 4,
    SQLIFT_APPLY_ERROR           = 5,
    SQLIFT_DRIFT_ERROR           = 6,
    SQLIFT_DESTRUCTIVE_ERROR     = 7,
    SQLIFT_BREAKING_CHANGE_ERROR = 8,
    SQLIFT_JSON_ERROR            = 9,
    SQLIFT_REBUILD_ERROR         = 10,
};
```

When an error occurs, the accompanying `char** err_msg` output is set to a
heap-allocated string describing the failure. The caller must free it with
`sqlift_free()`.

| Code | Meaning |
|------|---------|
| `SQLIFT_OK` | Success |
| `SQLIFT_ERROR` | General error (e.g. SQLite failure) |
| `SQLIFT_PARSE_ERROR` | Invalid DDL passed to `sqlift_parse()` |
| `SQLIFT_EXTRACT_ERROR` | Schema extraction from a live database failed |
| `SQLIFT_DIFF_ERROR` | Internal error during schema comparison |
| `SQLIFT_APPLY_ERROR` | SQL execution failed during `sqlift_apply()` (e.g. FK violation) |
| `SQLIFT_DRIFT_ERROR` | Schema was modified outside sqlift since the last `sqlift_apply()` |
| `SQLIFT_DESTRUCTIVE_ERROR` | Plan has destructive operations and `SQLIFT_ALLOW_DESTRUCTIVE` is not set in `opts.allow` |
| `SQLIFT_BREAKING_CHANGE_ERROR` | Plan has a data-dependent change and `SQLIFT_ALLOW_DATA_DEPENDENT` is not set in `opts.allow` |
| `SQLIFT_JSON_ERROR` | Invalid JSON or missing fields in plan JSON |
| `SQLIFT_REBUILD_ERROR` | Plan requires a SQLite table rebuild and neither `SQLIFT_ALLOW_REBUILD` nor (for pure-loosening rebuilds) `SQLIFT_ALLOW_LOOSEN` is set in `opts.allow` |

---

## Database handle

### `sqlift_db_open`

```c
sqlift_db* sqlift_db_open(const char* path, int flags,
                          int* err_type, char** err_msg);
```

Open a SQLite database and return an opaque handle.

**Parameters:**
- `path` -- database file path. Use `":memory:"` for an in-memory database.
- `flags` -- SQLite open flags. Pass 0 for the default
  (`SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE`).
- `err_type` -- receives the error code on failure.
- `err_msg` -- receives a heap-allocated error message on failure (free with
  `sqlift_free()`).

**Returns:** an opaque `sqlift_db*` handle, or `NULL` on error.

---

### `sqlift_db_close`

```c
void sqlift_db_close(sqlift_db* db);
```

Close a database handle and release its resources. Safe to call with `NULL`.

---

### `sqlift_db_exec`

```c
int sqlift_db_exec(sqlift_db* db, const char* sql, char** err_msg);
```

Execute one or more SQL statements with no result rows.

**Parameters:**
- `db` -- an open database handle.
- `sql` -- SQL to execute.
- `err_msg` -- receives a heap-allocated error message on failure (free with
  `sqlift_free()`).

**Returns:** 0 on success, non-zero on error.

---

### `sqlift_db_query_int64`

```c
int sqlift_db_query_int64(sqlift_db* db, const char* sql,
                          int64_t* result, char** err_msg);
```

Execute a query that returns a single `int64` value.

**Parameters:**
- `db` -- an open database handle.
- `sql` -- a SQL query returning one row with one integer column.
- `result` -- receives the value.
- `err_msg` -- receives a heap-allocated error message on failure.

**Returns:** 0 on success, non-zero on error.

---

### `sqlift_db_query_text`

```c
char* sqlift_db_query_text(sqlift_db* db, const char* sql, char** err_msg);
```

Execute a query that returns a single text value.

**Parameters:**
- `db` -- an open database handle.
- `sql` -- a SQL query returning one row with one text column.
- `err_msg` -- receives a heap-allocated error message on failure.

**Returns:** a heap-allocated string (free with `sqlift_free()`), or `NULL` on
error. Returns an empty string if the query produces no rows.

---

## Core functions

### `sqlift_open_scratch`

```c
sqlite3* sqlift_open_scratch(char** err_msg);
```

Open an empty in-memory database fit to run SQL from elsewhere: no ATTACH or
VACUUM INTO, a short list of pragmas, no extensions, only the functions SQLite
lets an untrusted schema call, nothing created outside `main`, values and
statements up to 8 MiB, defensive mode, untrusted schema, bounded run time.
`sqlift_parse` runs its DDL in one. Close with `sqlite3_close`.

### `sqlift_parse`

```c
char* sqlift_parse(const char* ddl, int* err_type, char** err_msg);
```

Parse SQL DDL statements into a schema. Internally creates a `:memory:` SQLite
database, executes the DDL, and extracts the resulting schema.

**Parameters:**
- `ddl` -- one or more DDL statements (`CREATE TABLE`, `CREATE INDEX`,
  `CREATE VIEW`, `CREATE TRIGGER`, `CREATE VIRTUAL TABLE`). Statements are
  separated by semicolons.
- `err_type` -- receives `SQLIFT_PARSE_ERROR` on failure.
- `err_msg` -- receives a heap-allocated error message on failure.

**Returns:** a heap-allocated JSON string representing the schema (see
[Schema JSON format](#schema-json-format)), or `NULL` on error. Free with
`sqlift_free()`.

**Example:**
```c
int err_type;
char* err_msg = NULL;
char* schema = sqlift_parse(
    "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL);"
    "CREATE INDEX idx_name ON users(name);",
    &err_type, &err_msg);
if (!schema) {
    fprintf(stderr, "Parse error: %s\n", err_msg);
    sqlift_free(err_msg);
}
// ... use schema ...
sqlift_free(schema);
```

---

### `sqlift_extract`

```c
char* sqlift_extract(sqlift_db* db, int* err_type, char** err_msg);
```

Extract the current schema from a live SQLite database by querying
`sqlite_master` and PRAGMAs (`table_xinfo`, `foreign_key_list`, `index_info`).

The `_sqlift_state` table and `sqlite_autoindex_*` entries are excluded.

**Parameters:**
- `db` -- an open database handle.
- `err_type` -- receives `SQLIFT_EXTRACT_ERROR` on failure.
- `err_msg` -- receives a heap-allocated error message on failure.

**Returns:** a heap-allocated JSON string representing the schema, or `NULL` on
error. Free with `sqlift_free()`.

---

### `sqlift_diff`

```c
char* sqlift_diff(const char* current_json, const char* desired_json,
                  int* err_type, char** err_msg);
```

Compare two schemas and produce a migration plan. This is a pure function -- it
does not access any database.

**Parameters:**
- `current_json` -- schema JSON as it exists now (typically from
  `sqlift_extract()`).
- `desired_json` -- schema JSON you want (typically from `sqlift_parse()`).
- `err_type` -- receives `SQLIFT_DIFF_ERROR` on failure. Data-dependent
  changes are **not** an error here: they are tagged `data_dependent: true`
  on the relevant `RebuildTable` operation; `sqlift_apply()` is the policy
  gate.
- `err_msg` -- receives a heap-allocated error message on failure.

**Returns:** a heap-allocated JSON string representing the migration plan (see
[Plan JSON format](#plan-json-format)), or `NULL` on error. Free with
`sqlift_free()`.

Returns a plan with an empty `operations` array if the schemas are identical.
Any redundant indexes in the desired schema are reported in the plan's
`warnings` array.

---

### `sqlift_apply`

```c
typedef struct sqlift_apply_options {
    unsigned int allow;  // bitmask of SQLIFT_ALLOW_*
} sqlift_apply_options;

#define SQLIFT_ALLOW_REBUILD        (1u << 0)
#define SQLIFT_ALLOW_DESTRUCTIVE    (1u << 1)
#define SQLIFT_ALLOW_LOOSEN         (1u << 2)
#define SQLIFT_ALLOW_DATA_DEPENDENT (1u << 3)
#define SQLIFT_ALLOW_DROP_DERIVED   (1u << 4)
#define SQLIFT_ALLOW_NONE           0u
#define SQLIFT_ALLOW_ALL            (SQLIFT_ALLOW_REBUILD | SQLIFT_ALLOW_DESTRUCTIVE \
                                     | SQLIFT_ALLOW_LOOSEN | SQLIFT_ALLOW_DATA_DEPENDENT \
                                     | SQLIFT_ALLOW_DROP_DERIVED)

int sqlift_apply(sqlift_db* db, const char* plan_json,
                 const sqlift_apply_options opts,
                 int* err_type, char** err_msg);
```

Execute a migration plan against a live database. The default policy denies
everything except pure additions; opt in to additional behaviours by ORing
flags into `opts.allow`.

**Parameters:**
- `db` -- an open database handle.
- `plan_json` -- the plan JSON to execute (from `sqlift_diff()` or
  deserialized).
- `opts.allow` -- bitmask of `SQLIFT_ALLOW_*` flags. Zero (the default) only
  permits operations that are pure additions (CREATE TABLE/INDEX/VIEW/TRIGGER,
  CREATE VIRTUAL TABLE, ALTER TABLE ADD COLUMN). Available flags:
  - `SQLIFT_ALLOW_REBUILD` -- SQLite's 12-step rebuild (column type change,
    drop CHECK/FK, reordering). Rows keep their rowids, an AUTOINCREMENT table
    never gives out an id again that it gave out before, and views and triggers,
    temporary ones included, stay as they were. The statistics ANALYZE gathered
    for the table are lost: run it again if the application uses it.
  - `SQLIFT_ALLOW_DESTRUCTIVE` -- drops (table, column, index, view, trigger,
    virtual table).
  - `SQLIFT_ALLOW_LOOSEN` -- rebuilds whose only changes are strict relaxations
    (drop CHECK/FK, NOT NULL becomes nullable). Independent of
    `SQLIFT_ALLOW_REBUILD`: a pure-loosening rebuild passes either gate.
  - `SQLIFT_ALLOW_DROP_DERIVED` -- removing an index, view or trigger entirely.
    They hold no rows, so this is narrower than `SQLIFT_ALLOW_DESTRUCTIVE`,
    which also permits it.
  - `SQLIFT_ALLOW_DATA_DEPENDENT` -- changes whose success depends on existing
    data (nullable→NOT NULL, new FK or CHECK on an existing table, new NOT NULL
    column without DEFAULT). Combine with `SQLIFT_ALLOW_REBUILD`: the data-
    dependent change still requires the underlying rebuild.
  - `SQLIFT_ALLOW_ALL` enables every currently-defined opt-in.
- `err_type` -- receives the error code on failure.
- `err_msg` -- receives a heap-allocated error message on failure.

**Returns:** 0 on success, non-zero on error.

**Possible errors:**
- `SQLIFT_REBUILD_ERROR` if the plan contains a `RebuildTable` operation and
  neither `SQLIFT_ALLOW_REBUILD` nor (for pure-loosening rebuilds)
  `SQLIFT_ALLOW_LOOSEN` is set.
- `SQLIFT_BREAKING_CHANGE_ERROR` if the plan contains a data-dependent change
  and `SQLIFT_ALLOW_DATA_DEPENDENT` is not set. The four data-dependent cases
  are: nullable column tightening to NOT NULL, new FK constraint on an
  existing table, new CHECK constraint on an existing table, and new NOT NULL
  column without DEFAULT.
- `SQLIFT_DESTRUCTIVE_ERROR` if the plan contains destructive operations and
  `SQLIFT_ALLOW_DESTRUCTIVE` is not set.
- `SQLIFT_DRIFT_ERROR` if the database schema has been modified since the last
  `sqlift_apply()` (detected via stored hash in `_sqlift_state`).
- `SQLIFT_APPLY_ERROR` if any SQL statement fails during execution (e.g. a
  foreign key check violation during a table rebuild).

**Examples:**

```c
// Strictest policy — only additive changes allowed.
sqlift_apply(db, plan, (sqlift_apply_options){0}, &et, &em);

// Permit a column type change (forces a SQLite rebuild).
sqlift_apply(db, plan,
             (sqlift_apply_options){.allow = SQLIFT_ALLOW_REBUILD},
             &et, &em);

// Permit any plan, including drops.
sqlift_apply(db, plan,
             (sqlift_apply_options){.allow = SQLIFT_ALLOW_ALL},
             &et, &em);
```

In C++ the cast on the compound literal can be omitted:

```cpp
sqlift_apply(db, plan, {.allow = SQLIFT_ALLOW_REBUILD}, &et, &em);
```

After successful execution, updates the schema hash and increments the
migration version counter in `_sqlift_state`.

---

## Utility functions

### `sqlift_migration_version`

```c
int64_t sqlift_migration_version(sqlift_db* db, int* err_type, char** err_msg);
```

Return the migration version counter. Starts at 0 (no migrations have run) and
increments by 1 each time `sqlift_apply()` executes a non-empty plan.

**Parameters:**
- `db` -- an open database handle.
- `err_type` -- receives the error code on failure.
- `err_msg` -- receives a heap-allocated error message on failure.

**Returns:** the current migration version (0 if no migrations have been
applied).

---

### `sqlift_detect_redundant_indexes`

```c
char* sqlift_detect_redundant_indexes(const char* schema_json,
                                      int* err_type, char** err_msg);
```

Analyse a schema for redundant indexes. Detects two kinds:

- **Prefix-duplicate:** a non-unique index whose columns are a prefix of
  another index on the same table (with the same `WHERE` clause).
- **PK-duplicate:** an index whose columns are a prefix of the table's
  `PRIMARY KEY` columns (non-unique), or an exact match (even if unique, since
  the PK already implies uniqueness).

`sqlift_diff()` calls this on the desired schema automatically, but it is also
available as a standalone function for direct schema analysis.

**Parameters:**
- `schema_json` -- schema JSON string.
- `err_type` -- receives the error code on failure.
- `err_msg` -- receives a heap-allocated error message on failure.

**Returns:** a heap-allocated JSON array of warnings (see
[Warning JSON format](#warning-json-format)), or `NULL` on error. Free with
`sqlift_free()`.

---

### `sqlift_schema_hash`

```c
char* sqlift_schema_hash(const char* schema_json,
                         int* err_type, char** err_msg);
```

Compute a deterministic SHA-256 hash of a schema. Used internally for drift
detection; also available for cross-language hash verification.

**Parameters:**
- `schema_json` -- schema JSON string.
- `err_type` -- receives the error code on failure.
- `err_msg` -- receives a heap-allocated error message on failure.

**Returns:** a heap-allocated hex-encoded SHA-256 hash string, or `NULL` on
error. Free with `sqlift_free()`.

---

## Memory management

### `sqlift_free`

```c
void sqlift_free(void* ptr);
```

Free any heap-allocated string or buffer returned by the C API. This includes
return values from `sqlift_parse()`, `sqlift_extract()`, `sqlift_diff()`,
`sqlift_detect_redundant_indexes()`, `sqlift_schema_hash()`,
`sqlift_db_query_text()`, and error messages.

Safe to call with `NULL`.

---

## JSON data formats

All data interchange between the caller and the C API uses JSON strings.

### Schema JSON format

Returned by `sqlift_parse()` and `sqlift_extract()`. Accepted by
`sqlift_diff()`, `sqlift_detect_redundant_indexes()`, and
`sqlift_schema_hash()`.

```json
{
  "tables": {
    "users": {
      "name": "users",
      "columns": [
        {
          "name": "id",
          "type": "INTEGER",
          "notnull": false,
          "default_value": "",
          "pk": 1,
          "collation": "",
          "generated": 0,
          "generated_expr": ""
        }
      ],
      "foreign_keys": [
        {
          "constraint_name": "",
          "from_columns": ["user_id"],
          "to_table": "users",
          "to_columns": ["id"],
          "on_update": "NO ACTION",
          "on_delete": "CASCADE"
        }
      ],
      "check_constraints": [
        {
          "name": "",
          "expression": "price > 0"
        }
      ],
      "pk_constraint_name": "",
      "without_rowid": false,
      "strict": false,
      "raw_sql": "CREATE TABLE users (...)"
    }
  },
  "indexes": {
    "idx_name": {
      "name": "idx_name",
      "table_name": "users",
      "columns": ["name"],
      "unique": false,
      "where_clause": "",
      "raw_sql": "CREATE INDEX idx_name ON users(name)"
    }
  },
  "views": {
    "recent_posts": {
      "name": "recent_posts",
      "sql": "CREATE VIEW recent_posts AS ..."
    }
  },
  "triggers": {
    "on_delete": {
      "name": "on_delete",
      "table_name": "users",
      "sql": "CREATE TRIGGER on_delete ..."
    }
  },
  "virtual_tables": {
    "messages_fts": {
      "name": "messages_fts",
      "module": "fts5",
      "args": "text, content",
      "raw_sql": "CREATE VIRTUAL TABLE messages_fts USING fts5(text, content)"
    }
  }
}
```

`virtual_tables` is omitted when empty so schemas without virtual tables keep
pre-feature JSON. FTS shadow tables (`sqlite_master.sql IS NULL`) are filtered
out of `tables`.

**Column fields:**

| Field | Type | Description |
|-------|------|-------------|
| `name` | string | Column name |
| `type` | string | Uppercase type (e.g. `"INTEGER"`, `"TEXT"`). Empty if untyped. |
| `notnull` | bool | Whether the column has a NOT NULL constraint |
| `default_value` | string | Raw SQL expression (e.g. `"0"`, `"'hello'"`). Empty if none. |
| `pk` | int | 0 = not primary key. 1+ = position in composite PK. |
| `collation` | string | e.g. `"NOCASE"`. Empty = default (BINARY). |
| `generated` | int | 0 = normal, 2 = virtual, 3 = stored |
| `generated_expr` | string | e.g. `"first_name \|\| ' ' \|\| last_name"`. Empty if not generated. |
| `fill` | string | Optional, SQLite only. Set it on a column of the desired schema: an SQL expression over the table as it was (`"upper(who)"`), which gives each row already there its value when the migration adds the column, by a rebuild. Without it those rows take the DEFAULT, if that gives the same value whenever and wherever it is evaluated; one that does not (`CURRENT_TIMESTAMP`, `random()`, an application's function) is refused by `sqlift_apply()` when the table has rows. Not part of the schema: neither the diff nor the hash compares it, and on a column the table already has it does nothing. |

**Table fields:**

| Field | Type | Description |
|-------|------|-------------|
| `name` | string | Table name |
| `columns` | array | Ordered by column ID |
| `foreign_keys` | array | Foreign key constraints |
| `check_constraints` | array | CHECK constraints |
| `pk_constraint_name` | string | Empty if unnamed (cosmetic only) |
| `without_rowid` | bool | `WITHOUT ROWID` table option |
| `strict` | bool | `STRICT` table option |
| `raw_sql` | string | Original `CREATE TABLE` from `sqlite_master` |

Equality comparison is structural -- it compares `name`, `columns`,
`foreign_keys`, `check_constraints`, `without_rowid`, and `strict`. The
`raw_sql` and `pk_constraint_name` fields are excluded from equality and from
`sqlift_schema_hash()` (cosmetic only).

**Foreign key fields:**

| Field | Type | Description |
|-------|------|-------------|
| `constraint_name` | string | Empty if unnamed (cosmetic only, excluded from equality) |
| `from_columns` | array | Source columns |
| `to_table` | string | Referenced table |
| `to_columns` | array | Referenced columns |
| `on_update` | string | `"NO ACTION"`, `"CASCADE"`, `"SET NULL"`, etc. |
| `on_delete` | string | `"NO ACTION"`, `"CASCADE"`, `"SET NULL"`, etc. |

**Index fields:**

| Field | Type | Description |
|-------|------|-------------|
| `name` | string | Index name |
| `table_name` | string | Table the index belongs to |
| `columns` | array | Indexed columns |
| `unique` | bool | Whether the index enforces uniqueness |
| `where_clause` | string | Partial index `WHERE` clause. Empty if not partial. |
| `raw_sql` | string | Original `CREATE INDEX` from `sqlite_master` (excluded from equality) |

**Virtual table fields:**

| Field | Type | Description |
|-------|------|-------------|
| `name` | string | Virtual table name |
| `module` | string | Module (e.g. `"fts5"`) |
| `args` | string | Argument list inside `USING module(...)`. Empty if no parens. |
| `raw_sql` | string | Original `CREATE VIRTUAL TABLE` from `sqlite_master` (excluded from equality) |

---

### Plan JSON format

Returned by `sqlift_diff()`. Accepted by `sqlift_apply()`.

```json
{
  "version": 1,
  "operations": [
    {
      "type": "CreateTable",
      "object_name": "users",
      "description": "Create table users",
      "sql": ["CREATE TABLE users (...)"],
      "destructive": false,
      "requires_rebuild": false,
      "loosens_only": false,
      "data_dependent": false
    }
  ],
  "warnings": [
    {
      "type": "RedundantIndex",
      "message": "index idx_name is a prefix duplicate of idx_name_email",
      "index_name": "idx_name",
      "covered_by": "idx_name_email",
      "table_name": "users"
    }
  ]
}
```

**Operation fields:**

| Field | Type | Description |
|-------|------|-------------|
| `type` | string | Operation type (see below) |
| `object_name` | string | The table, index, view, trigger, or virtual table name |
| `description` | string | Human-readable summary |
| `sql` | array | SQL statements to execute (in order) |
| `destructive` | bool | Whether this operation drops data |
| `requires_rebuild` | bool | Whether this operation requires SQLite's 12-step table rebuild (only `RebuildTable` ops set this) |
| `loosens_only` | bool | Whether every change in this rebuild is a strict relaxation (drop CHECK/FK, NOT NULL→nullable). Only ever true on `RebuildTable` ops |
| `data_dependent` | bool | Whether the operation's success depends on existing data (nullable→NOT NULL, new FK/CHECK on existing table, new NOT NULL column without DEFAULT) |
| `unfilled` | array | Omitted when empty. New columns whose DEFAULT depends on when or where it is evaluated and that have no `fill`. `sqlift_apply()` refuses the operation if the table has rows |

**Operation types:** `CreateTable`, `DropTable`, `RebuildTable`, `AddColumn`,
`CreateIndex`, `DropIndex`, `CreateView`, `DropView`, `CreateTrigger`,
`DropTrigger`, `CreateVirtualTable`, `DropVirtualTable`.

Virtual-table changes have no in-place path: any module/args change or
removal is `DropVirtualTable` then `CreateVirtualTable`. The drop is
destructive.

---

### Warning JSON format

Returned in the plan's `warnings` array and by
`sqlift_detect_redundant_indexes()`.

| Field | Type | Description |
|-------|------|-------------|
| `type` | string | Warning type (currently only `"RedundantIndex"`) |
| `message` | string | Human-readable description |
| `index_name` | string | The redundant index |
| `covered_by` | string | The covering index name, or `"PRIMARY KEY"` |
| `table_name` | string | The table both indexes belong to |
