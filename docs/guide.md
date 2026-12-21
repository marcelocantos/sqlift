# Guide

sqlift is a declarative SQLite schema migration library for C and Go.

## The problem with numbered migrations

Most migration tools -- goose, golang-migrate, Flyway, or hand-rolled scripts
-- work the same way. You write numbered SQL files: `001_create_users.sql`,
`007_add_email.sql`, `023_add_avatar.sql`, `031_rename_username.sql`,
`042_add_last_login.sql`. Each one is a delta. Your schema is the sum of every
delta ever written.

This model is broken in several ways.

**Your schema is scattered across dozens of files.** To understand what `users`
looks like today, you mentally replay every migration that ever touched it.
The actual structure exists nowhere as a single readable artefact. Hand a new
team member your migration directory and ask "what does our database look
like?" They cannot answer without reading every file in order.

**Merge conflicts on migration ordering.** Two developers on separate branches
both create `047_*.sql`. They discover the conflict at merge time. If the tool
uses timestamps instead of sequence numbers, conflicts are silent and ordering
is fragile -- two migrations that needed to run in a specific order may execute
in the wrong one.

**Migrations accumulate forever.** A three-year-old project has 200 migration
files. They can never be pruned because any database in the wild might be at
any version. The migration directory is append-only dead weight that nobody
reads but everybody ships.

**Errors surface at deploy time.** You write a migration, it passes on your
empty dev database, and it fails in production because existing data violates
the new constraint. You find out at 2am during a release.

**No single source of truth.** There is no file you can point to and say "this
is our database schema." The truth is a procedural history, not a declaration.

## The declarative alternative

sqlift takes a fundamentally different approach.

**One file, not forty.** You maintain a single `.sql` file containing `CREATE
TABLE`, `CREATE INDEX`, `CREATE VIEW`, `CREATE TRIGGER`, and `CREATE VIRTUAL
TABLE` statements. This file is your schema. It is also your documentation. A
new team member reads one file and knows exactly what the database looks like.

**Diff is automatic.** sqlift compares your declared schema against the live
database and computes the exact SQL operations needed to bring them in line.
You never write `ALTER TABLE` by hand.

**Diff is pure.** The comparison is a pure function that never touches a
database. You can diff two schemas in a unit test, in CI, in a pre-commit hook
-- anywhere you can run code.

**Data-dependent changes are tagged, then gated at apply.** If your schema
change would fail on a populated database -- nullable to NOT NULL, new
foreign key, new NOT NULL column without a default -- `diff()` still
returns a plan, with `data_dependent: true` on the rebuild op. `apply()`
rejects it unless you opt in. Not a silent 2am surprise on a dirty
instance.

**No ordering conflicts.** There are no numbered files. Two developers modify
the schema SQL independently. Merge conflicts are normal text conflicts on a
single file, resolved with normal merge tools.

For a hands-on walkthrough, see [Getting Started](getting-started.md).

## Core concepts

sqlift has four operations that form a pipeline:

```
schema.sql ──parse()──▶ Schema (desired)
                                         ╲
                                          diff() ──▶ MigrationPlan ──apply()──▶ DB updated
                                         ╱
live database ──extract()──▶ Schema (current)
```

**parse** loads DDL text into an in-memory SQLite database and extracts the
resulting schema. SQLite itself validates the DDL -- if it is not valid SQLite,
`parse()` reports an error immediately.

**extract** reads `sqlite_master` and PRAGMAs from a live database to build a
`Schema` value. sqlift's internal `_sqlift_state` table and SQLite's
auto-generated indexes are excluded automatically.

**diff** compares two `Schema` values and produces a `MigrationPlan` -- an
ordered list of SQL operations. This is a pure function. It never opens a
database connection, never reads a file, never performs I/O of any kind. You
can call it in a unit test with two in-memory schemas.

**apply** executes a plan's SQL against a live database. After a successful
migration, it stores a SHA-256 hash of the resulting schema in `_sqlift_state`
for drift detection on the next run.

Here is the basic workflow in both languages.

**C:**

```c
int err_type;
char* err_msg = NULL;
char* desired = sqlift_parse(
    "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL);",
    &err_type, &err_msg);
sqlift_db* db = sqlift_db_open("app.db", 0, &err_type, &err_msg);
char* current = sqlift_extract(db, &err_type, &err_msg);
char* plan = sqlift_diff(current, desired, &err_type, &err_msg);
sqlift_apply(db, plan, (sqlift_apply_options){0}, &err_type, &err_msg);
sqlift_free(plan);
sqlift_free(current);
sqlift_free(desired);
sqlift_db_close(db);
```

**Go:**

```go
desired, err := sqlift.Parse(`
    CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL);
`)
// handle err
db, _ := sqlift.Open("app.db")
defer db.Close()
current, err := sqlift.Extract(db)
plan, err := sqlift.Diff(current, desired)
if !plan.Empty() {
    err = sqlift.Apply(db, plan, sqlift.ApplyOptions{})
}
```

On first run against an empty database, the diff produces a `CreateTable`
operation. On subsequent runs with an unchanged schema, the diff is empty.
When the schema changes, sqlift computes the minimal set of operations to
bring the database in line.

## Schema input

sqlift accepts plain SQL -- the same DDL you would use to create the database
from scratch:

```sql
CREATE TABLE users (
    id INTEGER PRIMARY KEY,
    name TEXT NOT NULL,
    email TEXT UNIQUE,
    created_at TEXT NOT NULL DEFAULT (datetime('now'))
);

CREATE TABLE posts (
    id INTEGER PRIMARY KEY,
    user_id INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    title TEXT NOT NULL,
    body TEXT
);

CREATE INDEX idx_posts_user ON posts(user_id);

CREATE VIEW recent_posts AS
    SELECT * FROM posts ORDER BY id DESC LIMIT 100;

CREATE TRIGGER on_user_delete AFTER DELETE ON users
BEGIN
    DELETE FROM posts WHERE user_id = OLD.id;
END;

CREATE VIRTUAL TABLE posts_fts USING fts5(title, body);
```

Internally, sqlift loads this SQL into an in-memory SQLite database and reads
back the schema using `sqlite_master` and PRAGMAs. This means SQLite itself
validates your DDL -- if it is not valid SQLite, `parse()` raises a
`ParseError`.

## Inspecting plans

Every `MigrationPlan` is fully inspectable before execution. You can iterate
its operations and decide whether to proceed, log the plan, or present it for
human review.

**C:**

```c
char* plan = sqlift_diff(current, desired, &err_type, &err_msg);
// plan is a JSON string with "operations" array.
// Parse with any JSON library to inspect individual operations.
// Each operation has: type, object_name, description, sql, destructive.
printf("%s\n", plan);
```

**Go:**

```go
plan, err := sqlift.Diff(current, desired)
for _, op := range plan.Operations() {
    fmt.Println(op.Description)
    for _, sql := range op.SQL {
        fmt.Println("  " + sql)
    }
    if op.Destructive {
        fmt.Println("  [DESTRUCTIVE]")
    }
}
```

Each `Operation` carries:

- `type` / `Type` -- what kind of operation (see [Operation types](#operation-types-and-ordering))
- `object_name` / `ObjectName` -- the table, index, view, or trigger being affected
- `description` / `Description` -- a human-readable summary
- `sql` / `SQL` -- the exact SQL statements that will be executed
- `destructive` / `Destructive` -- whether this operation drops data
- `requires_rebuild` / `RequiresRebuild` -- whether this is a 12-step table rebuild
- `loosens_only` / `LoosensOnly` -- whether every change in this rebuild is a constraint relaxation
- `data_dependent` / `DataDependent` -- whether success depends on existing data

## Destructive operations

sqlift distinguishes between safe and destructive operations. Destructive
operations are those that lose data:

- Dropping a table
- Dropping an index
- Dropping a virtual table
- Removing a column (via table rebuild)

`apply()` is strict by default: only pure additive changes (CREATE TABLE, ADD
COLUMN, etc.) are permitted. To allow more invasive operations, set bits in
`opts.allow`:

| Flag | What it permits |
|---|---|
| `SQLIFT_ALLOW_REBUILD` / `AllowRebuild` | SQLite's 12-step table rebuild (column type change, dropping a CHECK/FK, reordering) |
| `SQLIFT_ALLOW_DESTRUCTIVE` / `AllowDestructive` | Drops: tables, columns (via rebuild), indexes, views, triggers, virtual tables |
| `SQLIFT_ALLOW_LOOSEN` / `AllowLoosen` | Pure-loosening rebuilds (drop CHECK/FK, NOT NULL→nullable). Lets you express a backwards-compatible-only policy |
| `SQLIFT_ALLOW_DROP_DERIVED` / `AllowDropDerived` | Removing an index, view or trigger entirely. They hold no rows; `AllowDestructive` also permits it |
| `SQLIFT_ALLOW_DATA_DEPENDENT` / `AllowDataDependent` | Changes whose success depends on existing data (nullable→NOT NULL, new FK/CHECK on existing table, new NOT NULL column without DEFAULT). Combine with `AllowRebuild` |
| `SQLIFT_ALLOW_ALL` / `AllowAll` | Everything currently defined |

This is a safety net: in development you typically allow most things, while in
production the refusal gives you a chance to review the plan and confirm the
change is intentional. The two gates are independent -- you can allow a
non-destructive rebuild without allowing drops.

**C:**

```c
// Strictest -- only additive changes succeed.
sqlift_apply(db, plan, (sqlift_apply_options){0}, &err_type, &err_msg);

// Permit a column type change (rebuild) but not drops.
sqlift_apply(db, plan,
             (sqlift_apply_options){.allow = SQLIFT_ALLOW_REBUILD},
             &err_type, &err_msg);

// Permit anything.
sqlift_apply(db, plan,
             (sqlift_apply_options){.allow = SQLIFT_ALLOW_ALL},
             &err_type, &err_msg);
```

**Go:**

```go
// Strictest -- returns *RebuildError or *DestructiveError as needed.
err := sqlift.Apply(db, plan, sqlift.ApplyOptions{})

// Permit rebuilds but not drops.
err = sqlift.Apply(db, plan, sqlift.ApplyOptions{Allow: sqlift.AllowRebuild})

// Permit anything.
err = sqlift.Apply(db, plan, sqlift.ApplyOptions{Allow: sqlift.AllowAll})
```

## Data-dependent changes

`diff()` flags schema changes whose success depends on existing data --
changes that might work on an empty database but fail on a populated one --
by tagging the resulting `RebuildTable` op with `data_dependent: true`.
`apply()` rejects plans containing such ops with `BreakingChangeError`
unless `SQLIFT_ALLOW_DATA_DEPENDENT` (C) / `AllowDataDependent` (Go) is set.

There are four detected cases:

1. **Nullable to NOT NULL.** An existing nullable column becomes NOT NULL.
   Rows containing NULL values in that column would cause the table rebuild to
   fail. Whether this succeeds depends entirely on the data -- it might work on
   your dev database and fail in production.

2. **New foreign key on existing table.** Adding an FK constraint to a table
   that already has data. If any rows contain values that do not match the
   referenced table, the FK check at the end of the rebuild fails.

3. **New CHECK constraint on existing table.** Adding a CHECK constraint to a
   table that already has data. Existing rows may violate the new constraint,
   and there is no way to know without scanning every row.

4. **New NOT NULL column without DEFAULT.** Adding a column that is NOT NULL
   with no DEFAULT value. Existing rows cannot be populated -- SQLite has no
   value to put in the new column.

**Inspecting the plan:**

```c
// C: plan JSON ops carry a `data_dependent` boolean.
```

```go
// Go:
plan, _ := sqlift.Diff(current, desired)
for _, op := range plan.Operations() {
    if op.DataDependent {
        log.Printf("data-dependent: %s", op.Description)
    }
}
```

**Opting in (when you know your data is clean):**

```c
sqlift_apply(db, plan,
             (sqlift_apply_options){.allow = SQLIFT_ALLOW_REBUILD
                                            | SQLIFT_ALLOW_DATA_DEPENDENT},
             &err_type, &err_msg);
```

```go
sqlift.Apply(db, plan, sqlift.ApplyOptions{
    Allow: sqlift.AllowRebuild | sqlift.AllowDataDependent,
})
```

A common workaround for the cases where you can't guarantee clean data is
the two-step migration: first add a new table or column with the desired
schema and migrate data at the application level, then retire the old
structure in a subsequent release.

## Redundant index detection

`diff()` analyses the desired schema for redundant indexes and includes
warnings in the returned plan. Two types of redundancy are detected:

**Prefix-duplicate indexes.** If index A covers columns `(name, email)` and
index B covers only `(name)` on the same table, B is redundant -- A already
handles lookups on `name` alone. However, if B is `UNIQUE`, it is NOT flagged
because it enforces a uniqueness constraint that A does not.

**PK-duplicate indexes.** An explicit index whose columns match or are a prefix
of the table's `PRIMARY KEY`. SQLite maintains an implicit index on PK columns,
so an explicit index duplicating them wastes space. A `UNIQUE` index that
exactly matches the PK columns is also flagged (the PK already implies
uniqueness), but a `UNIQUE` index on a strict prefix of the PK is not (it
enforces a tighter constraint).

Warnings are informational -- they do not prevent `diff()` or `apply()` from
succeeding. Inspect them to clean up unnecessary indexes:

**C:**

```c
char* plan = sqlift_diff(current, desired, &err_type, &err_msg);
// The plan JSON includes a "warnings" array.
// Parse the JSON to inspect warnings.
```

**Go:**

```go
plan, err := sqlift.Diff(current, desired)
for _, w := range plan.Warnings() {
    log.Println(w.Message)
}
```

You can also analyse a schema independently:

**C:**

```c
char* warnings = sqlift_detect_redundant_indexes(desired, &err_type, &err_msg);
// warnings is a JSON array of warning objects.
sqlift_free(warnings);
```

**Go:**

```go
warnings := sqlift.DetectRedundantIndexes(desired)
```

## Drift detection

sqlift stores a SHA-256 hash of the schema in a `_sqlift_state` table after
each successful migration. On the next `apply()`, it compares the stored hash
against the actual database schema. If they differ -- meaning someone or
something modified the schema outside of sqlift -- it reports a `DriftError`.

This catches accidental manual `ALTER TABLE` statements, other tools modifying
the schema, or bugs that issue raw DDL.

The `_sqlift_state` table is automatically excluded from schema extraction, so
it does not appear in diffs or interfere with your schema definitions.

**C:**

```c
int rc = sqlift_apply(db, plan, (sqlift_apply_options){0}, &err_type, &err_msg);
if (err_type == SQLIFT_DRIFT_ERROR) {
    fprintf(stderr, "Schema was modified outside of sqlift: %s\n", err_msg);
    sqlift_free(err_msg);
}
```

**Go:**

```go
err := sqlift.Apply(db, plan, sqlift.ApplyOptions{})
var driftErr *sqlift.DriftError
if errors.As(err, &driftErr) {
    log.Println("Schema was modified outside of sqlift:", driftErr.Msg)
}
```

## How changes are applied

### AddColumn fast path

When the only change to a table is appending new nullable columns (or NOT NULL
columns with a DEFAULT value), sqlift uses `ALTER TABLE ... ADD COLUMN`. This
is fast and does not touch existing data.

SQLite adds a column in place only when its DEFAULT is a literal. One with an
expression (`DEFAULT (lower('N'))`) or `CURRENT_TIMESTAMP`, `CURRENT_DATE` or
`CURRENT_TIME` it refuses as soon as the table has a row, so for those sqlift
plans a rebuild, whether there are rows or not. That needs
`SQLIFT_ALLOW_REBUILD`.

### 12-step table rebuild

For any other table modification -- removing a column, changing a type, changing
nullability, modifying foreign keys, adding constraints -- sqlift uses SQLite's
recommended [12-step table rebuild](https://www.sqlite.org/lang_altertable.html):

1. Disable foreign keys
2. Begin a savepoint
3. Create a new table with the desired schema
4. Copy data from the old table (common columns only)
5. Drop the old table
6. Rename the new table
7. Recreate indexes
8. Recreate triggers
9. Recreate views referencing the table
10. Run foreign key check
11. Release the savepoint
12. Re-enable foreign keys

Data in columns that exist in both the old and new schemas is preserved.
Columns that only exist in the old schema are dropped. New columns get their
DEFAULT value (or NULL if no default is specified), evaluated in the database
being migrated. To give the rows already there another value, set the column's
`fill` in the desired schema's JSON (`Column.Fill` in Go).

A DEFAULT that depends on when or where it is evaluated (`CURRENT_TIMESTAMP`,
`(random())`, a function of the application's) says nothing of a row written
before. If the table has rows and the column has no `fill`, `sqlift_apply()`
refuses with `SQLIFT_BREAKING_CHANGE_ERROR`, whatever the flags, and changes
nothing. If the value of the moment will do for the old rows, say so: set
`fill` to the DEFAULT's own expression.

Step 1 cannot take effect inside a transaction. There, with foreign keys on,
dropping the old table would carry out `ON DELETE CASCADE`, `SET NULL` or
`SET DEFAULT` on the rows that refer to it, so `sqlift_apply()` refuses the
rebuild of a table that has such children. Migrate outside the transaction.

### Indexes, views, and triggers

Changed indexes are dropped and recreated. Views and triggers are compared by
their normalised SQL text; if the text differs, they are dropped and recreated.

## Operation types and ordering

| Type | Description | Destructive |
|------|-------------|-------------|
| `CreateTable` | Create a new table | No |
| `DropTable` | Drop a table | Yes |
| `RebuildTable` | Rebuild a table (12-step) | If columns are removed |
| `AddColumn` | Add a column via ALTER TABLE | No |
| `CreateIndex` | Create a new index | No |
| `DropIndex` | Drop an index | Yes |
| `CreateView` | Create a new view | No |
| `DropView` | Drop a view | Yes (if permanently removed) |
| `CreateTrigger` | Create a new trigger | No |
| `DropTrigger` | Drop a trigger | Yes (if permanently removed) |
| `CreateVirtualTable` | Create a `CREATE VIRTUAL TABLE` | No |
| `DropVirtualTable` | Drop a virtual table (and its shadow tables) | Yes |

sqlift orders operations to avoid constraint violations:

1. Drop triggers
2. Drop views
3. Drop indexes
4. Table operations (creates, rebuilds, drops)
5. Virtual table operations (drops then creates)
6. Create indexes
7. Create views
8. Create triggers

Within table operations, new tables are created before tables that reference
them via foreign keys. Views and triggers are ordered by dependency analysis --
sqlift extracts SQL references from each object and uses topological sort
(Kahn's algorithm) to ensure dependents are dropped before their dependencies
and created after them. A circular dependency raises a `DiffError`.

## Feature details

### CHECK constraints

sqlift detects `CHECK` constraints, both unnamed and named (via `CONSTRAINT
name CHECK(...)`):

```sql
CREATE TABLE products (
    id INTEGER PRIMARY KEY,
    price REAL CHECK(price > 0),
    CONSTRAINT valid_name CHECK(length(name) > 0)
);
```

CHECK constraints are included in structural equality comparisons. Changing a
CHECK expression triggers a table rebuild. Adding a CHECK constraint to an
existing table is a breaking change -- existing rows may violate the new
constraint, so `diff()` tags the rebuild op `data_dependent: true` and
`apply()` raises `BreakingChangeError` unless `AllowDataDependent` is set.

### COLLATE clauses

Column collation sequences are extracted and compared. The default collation
(BINARY) is stored as an empty string. Changing a column's collation triggers
a table rebuild.

```sql
CREATE TABLE users (
    id INTEGER PRIMARY KEY,
    name TEXT COLLATE NOCASE
);
```

### GENERATED columns

sqlift supports `GENERATED ALWAYS AS (expr) STORED` and `GENERATED ALWAYS AS
(expr) VIRTUAL` columns:

```sql
CREATE TABLE people (
    id INTEGER PRIMARY KEY,
    first_name TEXT,
    last_name TEXT,
    full_name TEXT GENERATED ALWAYS AS (first_name || ' ' || last_name) STORED
);
```

Generated columns cannot be added via `ALTER TABLE ADD COLUMN` -- they always
require a table rebuild. During rebuilds, generated columns are excluded from
the `INSERT INTO ... SELECT` data copy since their values are computed
automatically.

### Virtual tables

sqlift extracts `CREATE VIRTUAL TABLE <name> USING <module>(<args>)` into
`virtual_tables` (C JSON) / `Schema.VirtualTables` (Go). FTS shadow tables
(`sqlite_master.sql IS NULL`) are filtered out of regular `tables` so they
are not drop-candidates.

There is no in-place alter: any change to module or args, or a removal, is
`DropVirtualTable` then `CreateVirtualTable`. The drop is destructive and
requires `SQLIFT_ALLOW_DESTRUCTIVE` / `AllowDestructive`. Creating a new
virtual table is additive.

```sql
CREATE VIRTUAL TABLE messages_fts USING fts5(text, content);
```

### STRICT tables

sqlift detects the `STRICT` table option:

```sql
CREATE TABLE data (
    id INTEGER PRIMARY KEY,
    value TEXT NOT NULL
) STRICT;
```

The `strict` flag is included in structural equality. Changing it triggers a
table rebuild.

## JSON serialisation

Migration plans can be serialised to JSON for storage, review in CI, or
transmission between environments. The JSON format is versioned (`"version":
1`). Deserialisation validates all required fields and raises `JsonError` /
`JSONError` on any parsing or validation failure.

**C:**

```c
// sqlift_diff() returns the plan as a JSON string directly.
// Save it to a file, send over HTTP, log it, etc.
char* plan = sqlift_diff(current, desired, &err_type, &err_msg);

// Later, pass the saved JSON string to sqlift_apply():
sqlift_apply(db, plan, (sqlift_apply_options){0}, &err_type, &err_msg);
sqlift_free(plan);
```

**Go:**

```go
data, err := sqlift.ToJSON(plan)

restored, err := sqlift.FromJSON(data)
err = sqlift.Apply(db, restored, sqlift.ApplyOptions{})
```

## Cross-language compatibility

The C and Go implementations produce identical SHA-256 schema hashes. A
database migrated by one implementation can be continued by the other without
triggering drift detection. JSON-serialised migration plans are interchangeable
between the two implementations as well -- you can generate a plan in Go,
serialise it, and apply it from C, or vice versa.

## What sqlift does not do

**Rename detection.** If a column disappears and a new one appears, sqlift
treats this as a drop and an add. It will never guess that you meant to rename
something. If you need to preserve data across a schema change that resembles a
rename, do it in two releases:

1. Add the new column/table, deploy application code that copies data
2. Remove the old column/table in a subsequent release

**Data migration.** sqlift is a schema tool. It does not transform, backfill,
or migrate data. If a schema change requires data transformation (e.g.
splitting a name column into first and last), handle that in application code
between the diff and the apply, or in a separate migration step.

**Cross-database support.** sqlift is SQLite-only by design. It exploits
SQLite-specific PRAGMAs and behaviours rather than abstracting across database
engines.

## Error handling

Errors are reported via error codes in C and error values in Go.

**C error codes** (returned via `int* err_type` output parameter):

| Code | Returned when |
|------|---------------|
| `SQLIFT_PARSE_ERROR` | DDL passed to `sqlift_parse()` is invalid |
| `SQLIFT_EXTRACT_ERROR` | Schema extraction from a live database fails |
| `SQLIFT_DIFF_ERROR` | Schema comparison encounters an internal error |
| `SQLIFT_APPLY_ERROR` | SQL execution fails during `sqlift_apply()` (e.g. FK violation) |
| `SQLIFT_DESTRUCTIVE_ERROR` | Plan has destructive ops and `SQLIFT_ALLOW_DESTRUCTIVE` is not set |
| `SQLIFT_REBUILD_ERROR` | Plan requires a SQLite rebuild and neither `SQLIFT_ALLOW_REBUILD` nor (for pure-loosening rebuilds) `SQLIFT_ALLOW_LOOSEN` is set |
| `SQLIFT_DRIFT_ERROR` | Schema was modified outside of sqlift since last apply |
| `SQLIFT_BREAKING_CHANGE_ERROR` | Plan has a data-dependent change and `SQLIFT_ALLOW_DATA_DEPENDENT` is not set |
| `SQLIFT_JSON_ERROR` | Invalid JSON or missing fields in plan JSON |

On failure, the accompanying `char** err_msg` output is set to a heap-allocated
descriptive message. The caller must free it with `sqlift_free()`.

**Go error types** (independent struct types implementing `error`; use
`errors.As` to match):

| Error type | Returned when |
|------------|---------------|
| `*ParseError` | DDL passed to `Parse()` is invalid |
| `*ExtractError` | Schema extraction from a live database fails |
| `*DiffError` | Schema comparison encounters an internal error |
| `*ApplyError` | SQL execution fails during `Apply()` (e.g. FK violation) |
| `*DestructiveError` | Plan has destructive ops and `AllowDestructive` is not set in `opts.Allow` |
| `*RebuildError` | Plan requires a SQLite rebuild and neither `AllowRebuild` nor (for pure-loosening rebuilds) `AllowLoosen` is set |
| `*DriftError` | Schema was modified outside of sqlift since last apply |
| `*BreakingChangeError` | Plan has a data-dependent change and `AllowDataDependent` is not set in `opts.Allow` |
| `*JSONError` | Invalid JSON or missing fields in `FromJSON()` |

Each error type has a `Msg` field with a descriptive message.

## Database handle (C)

The C API provides an opaque `sqlift_db` handle for managing SQLite connections.
The Go implementation wraps this handle, providing its own `Database` type.

```c
// Open a database
int err_type;
char* err_msg = NULL;
sqlift_db* db = sqlift_db_open("app.db", 0, &err_type, &err_msg);

// Execute SQL with no result
sqlift_db_exec(db, "INSERT INTO users (name) VALUES ('Alice')", &err_msg);

// Query a single value
int64_t count;
sqlift_db_query_int64(db, "SELECT count(*) FROM users", &count, &err_msg);

// Close when done
sqlift_db_close(db);
```

---

For complete API details, see [C Reference](reference.md) and
[Go Reference](reference-go.md).
