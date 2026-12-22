# Stability

## Commitment

Version 1.0 represents a backwards-compatibility contract. After 1.0, any
breaking change to the public API (C or Go), error codes, JSON interchange
format, or `_sqlift_state` schema would require forking the project into a new
product (e.g. `sqlift2`). The pre-1.0 period exists to get these surfaces right.

Both the C and Go implementations share the same schema hash serialization
format for cross-language drift detection.

## Interaction surface catalogue

Snapshot as of v0.21.0.

### C API

Two files: `dist/sqlift.h` (C-only header) + `dist/sqlift.cpp` (implementation).
All functions use `extern "C"` linkage. Data interchange is JSON strings.

#### Version macros

```c
#define SQLIFT_VERSION       "0.21.0"
#define SQLIFT_VERSION_MAJOR 0
#define SQLIFT_VERSION_MINOR 21
#define SQLIFT_VERSION_PATCH 0
```

**Stable.** Mechanical; updated each release.

#### Error codes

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

// Atomic permission bits accepted in sqlift_apply_options.allow.
#define SQLIFT_ALLOW_REBUILD        (1u << 0)
#define SQLIFT_ALLOW_DESTRUCTIVE    (1u << 1)
#define SQLIFT_ALLOW_LOOSEN         (1u << 2)
#define SQLIFT_ALLOW_DATA_DEPENDENT (1u << 3)
#define SQLIFT_ALLOW_DROP_DERIVED   (1u << 4)
#define SQLIFT_ALLOW_NONE           0u
#define SQLIFT_ALLOW_ALL            (SQLIFT_ALLOW_REBUILD | SQLIFT_ALLOW_DESTRUCTIVE \
                                     | SQLIFT_ALLOW_LOOSEN | SQLIFT_ALLOW_DATA_DEPENDENT \
                                     | SQLIFT_ALLOW_DROP_DERIVED)

typedef struct sqlift_apply_options {
    unsigned int allow;  // bitmask of SQLIFT_ALLOW_*; 0 = deny everything
} sqlift_apply_options;
```

**Stable.** New error codes and allow bits may be added (additive). Existing
codes and their numeric values will not change. Zero-init of
`sqlift_apply_options` is the strictest policy. Callers that do not set a
new bit inherit the safe (deny) behaviour.

#### Database handle

```c
typedef struct sqlift_db sqlift_db;

sqlift_db* sqlift_db_open(const char* path, int flags,
                          int* err_type, char** err_msg);
void       sqlift_db_close(sqlift_db* db);
int        sqlift_db_exec(sqlift_db* db, const char* sql, char** err_msg);
int        sqlift_db_query_int64(sqlift_db* db, const char* sql,
                                 int64_t* result, char** err_msg);
char*      sqlift_db_query_text(sqlift_db* db, const char* sql,
                                char** err_msg);
```

**Stable.** Opaque handle wrapping a SQLite connection or an executor.
Query functions are convenience helpers for tests and simple consumers.

```c
typedef struct sqlite3 sqlite3;
sqlift_db* sqlift_db_wrap_sqlite(sqlite3* handle,
                                 int* err_type, char** err_msg);

enum sqlift_engine {
    SQLIFT_ENGINE_SQLITE   = 0,
    SQLIFT_ENGINE_POSTGRES = 1,
};

typedef struct sqlift_exec {
    void* ctx;
    int (*exec)(void* ctx, const char* sql, char** err_msg);
    int (*query)(void* ctx, const char* sql,
                 void (*row)(void* row_ctx, int ncols, const char* const* cols),
                 void* row_ctx, char** err_msg);
} sqlift_exec;

sqlift_db* sqlift_db_wrap_exec(int engine, sqlift_exec exec,
                               int* err_type, char** err_msg);
char*      sqlift_parse_on(sqlift_db* db, const char* ddl,
                           int* err_type, char** err_msg);
```

**Fluid** (new in v0.19.0). `sqlift_db_wrap_sqlite` borrows an open
connection. `sqlift_db_wrap_exec` and `sqlift_parse_on` wrap a live
Postgres server without putting `libpq` in this header.
`SQLIFT_ALLOW_REBUILD` on Postgres means `ALTER COLUMN TYPE` (table
rewrite), not the SQLite 12-step rebuild. Schema JSON may include
`"dialect":"postgres"`. On Postgres, apply runs in a transaction and
writes its hash and version after the commit, and it keeps them in
`sqlpipe._sqlift_state`: that schema name is its one consumer's and is
not yet configurable.

#### Core functions

```c
sqlite3* sqlift_open_scratch(char** err_msg);
char*   sqlift_parse(const char* ddl, int* err_type, char** err_msg);
char*   sqlift_extract(sqlift_db* db, int* err_type, char** err_msg);
char*   sqlift_diff(const char* current_json, const char* desired_json,
                    int* err_type, char** err_msg);
int     sqlift_apply(sqlift_db* db, const char* plan_json,
                     const sqlift_apply_options opts,
                     int* err_type, char** err_msg);
int64_t sqlift_migration_version(sqlift_db* db, int* err_type, char** err_msg);
```

**Stable.** The core workflow (parse, extract, diff, apply) plus
migration_version.

#### Utility functions

```c
char* sqlift_detect_redundant_indexes(const char* schema_json,
                                      int* err_type, char** err_msg);
char* sqlift_schema_hash(const char* schema_json,
                         int* err_type, char** err_msg);
char* sqlift_schema_hash_v1(const char* schema_json,
                            int* err_type, char** err_msg);
```

**Stable**, except `sqlift_schema_hash_v1`, which is **Fluid** (new in
v0.19.0). `detect_redundant_indexes` is also called automatically by
`sqlift_diff()`, with results in the plan's `warnings` array.
`sqlift_schema_hash` returns `"v2:"` followed by the SHA-256 in hex since
v0.19.0 (67 characters; it was the 64 hex characters alone), and covers
UNIQUE constraints, column-level CHECKs and index column lists.
`sqlift_schema_hash_v1` is the hash as v0.18.0 computed it. The hash
stored in `_sqlift_state` has the same prefix: a database a v0.19.0
apply has touched is reported as drifted by a v0.18.0 apply.

#### Memory management

```c
void sqlift_free(void* ptr);
```

**Stable.** All heap-allocated return values (including error messages) must be
freed with this function.

#### JSON interchange formats

**Schema JSON** (returned by `sqlift_parse`, `sqlift_extract`):

Top-level keys: `tables`, `indexes`, `views`, `triggers`, `virtual_tables`
(maps keyed by name), and optionally `dialect` and `schema`. `virtual_tables` is omitted when empty so schemas
without virtual tables keep pre-feature JSON.

Table fields: `name`, `columns`, `foreign_keys`, `check_constraints`,
`unique_constraints` (new in v0.19.0; omitted when empty),
`pk_constraint_name`, `without_rowid`, `strict`, `raw_sql`.

Column fields: `name`, `type`, `notnull`, `default_value`, `pk`, `collation`,
`generated` (0/2/3), `generated_expr`, `fill` (optional, input only: the value
of the rows already there when a migration adds the column).

ForeignKey fields: `constraint_name`, `from_columns`, `to_table`, `to_columns`,
`on_update`, `on_delete`.

CheckConstraint fields: `name`, `expression`, `column` (new in v0.19.0:
the column a column-level CHECK is attached to; omitted for a table-level
one).

Index fields: `name`, `table_name`, `columns`, `unique`, `where_clause`,
`definition` (new in v0.19.0: the column list as written; omitted when
not recorded), `raw_sql`.

A schema JSON written by v0.18.0 is still read. It has no
`unique_constraints` and no column-level CHECKs, so diffing it against a
v0.19.0 extract of the same database plans a `RebuildTable` for any table
that has either.

View fields: `name`, `sql`.

Trigger fields: `name`, `table_name`, `sql`.

VirtualTable fields: `name`, `module`, `args`, `raw_sql`. Equality is
structural (`name`, `module`, `args`); `raw_sql` is excluded so whitespace
differences do not trigger drop+recreate. FTS shadow tables (`sql IS NULL`
in `sqlite_master`) are filtered out of `tables` and do not appear here.

**Plan JSON** (returned by `sqlift_diff`, accepted by `sqlift_apply`):

Top-level: `version` (int, currently 1), `operations` (array), `warnings`
(array).

Operation fields: `type`, `object_name`, `description`, `sql`,
`destructive`, `requires_rebuild`, `loosens_only`, `data_dependent`,
`unfilled` (optional; new in v0.20.0).

Operation types: `CreateTable`, `DropTable`, `RebuildTable`, `AddColumn`,
`CreateIndex`, `DropIndex`, `CreateView`, `DropView`, `CreateTrigger`,
`DropTrigger`, `CreateVirtualTable`, `DropVirtualTable`, and on Postgres
`DropColumn`, `AlterColumnType`, `SetNotNull`, `DropNotNull`, `SetDefault`,
`DropDefault`, `AddConstraint`, `DropConstraint` (new in v0.19.0). On
SQLite, adding a UNIQUE constraint or a column-level CHECK to an existing
table is a data-dependent rebuild, and removing one is a loosening rebuild.

`sqlift_diff` is pure and always serialises a plan. Data-dependent changes
are tagged `data_dependent: true` on the `RebuildTable` op (SQLite) or on
the Postgres op that makes the change. The policy
gate is `sqlift_apply`, which returns `SQLIFT_BREAKING_CHANGE_ERROR` unless
`SQLIFT_ALLOW_DATA_DEPENDENT` is set. Virtual-table changes are always
drop+recreate (`DropVirtualTable` then `CreateVirtualTable`); there is no
in-place alter.

**Warning JSON** (in plan `warnings` and from `sqlift_detect_redundant_indexes`):

Fields: `type`, `message`, `index_name`, `covered_by`, `table_name`.

Warning types: `RedundantIndex`.

**Stable.** JSON format is versioned. New fields and warning/operation types can
be added without breaking existing consumers.

### Go API

Module: `github.com/marcelocantos/sqlift/go/sqlift`

Requires CGo. Wraps the C implementation via `extern "C"`.

#### Core functions

```go
func Open(path string) (*Database, error)
func Parse(ddl string) (Schema, error)
func Extract(db *Database) (Schema, error)
func Diff(current, desired Schema) (MigrationPlan, error)
func Apply(db *Database, plan MigrationPlan, opts ApplyOptions) error
func MigrationVersion(db *Database) (int64, error)
func DetectRedundantIndexes(schema Schema) []Warning
```

**Stable.** The Go API wraps the C functions directly. `*Database` is an opaque
handle wrapping `sqlift_db*` (no `database/sql` or third-party driver).

#### Database type

```go
type Database struct { /* opaque C handle */ }

func Open(path string) (*Database, error)
func (d *Database) Close()
func (d *Database) Exec(sql string) error
func (d *Database) QueryInt64(sql string) (int64, error)
func (d *Database) QueryText(sql string) (string, error)
```

**Stable.** Wraps the C `sqlift_db` handle with idiomatic Go methods.

#### Schema types

```go
type GeneratedType int

const (
    GeneratedNormal  GeneratedType = 0
    GeneratedVirtual GeneratedType = 2
    GeneratedStored  GeneratedType = 3
)

type Column struct {
    Name, Type    string
    NotNull       bool
    DefaultValue  string
    PK            int
    Collation     string
    Generated     GeneratedType
    GeneratedExpr string
}

type CheckConstraint struct {
    Name       string
    Expression string
    Column     string   // New in v0.19.0; empty for a table-level CHECK.
}

type ForeignKey struct {
    ConstraintName string     // Cosmetic; excluded from Equal and Hash.
    FromColumns    []string
    ToTable        string
    ToColumns      []string
    OnUpdate       string     // Default "NO ACTION".
    OnDelete       string     // Default "NO ACTION".
}

type Table struct {
    Name             string
    Columns          []Column
    ForeignKeys      []ForeignKey
    CheckConstraints []CheckConstraint
    UniqueConstraints [][]string // New in v0.19.0.
    PKConstraintName string   // Cosmetic; excluded from Equal and Hash.
    WithoutRowid     bool
    Strict           bool
    RawSQL           string   // Excluded from Equal and Hash.
}

type Index struct {
    Name, TableName string
    Columns         []string
    Unique          bool
    WhereClause     string
    Definition      string   // New in v0.19.0: the column list as written.
    RawSQL          string   // Excluded from Equal and Hash.
}

type View    struct { Name, SQL string }
type Trigger struct { Name, TableName, SQL string }

type VirtualTable struct {
    Name, Module, Args string
    RawSQL             string   // Excluded from Equal and Hash.
}

type Schema struct {
    Tables        map[string]Table
    Indexes       map[string]Index
    Views         map[string]View
    Triggers      map[string]Trigger
    VirtualTables map[string]VirtualTable  // omitempty in JSON when empty.
}

func (s Schema) Equal(o Schema) bool
func (s Schema) Hash() string
```

**Stable.** Mirrors the C JSON schema types with Go naming conventions.

#### Warning types

```go
type WarningType int

const (
    RedundantIndex WarningType = iota
)

type Warning struct {
    Type      WarningType
    Message   string
    IndexName string
    CoveredBy string
    TableName string
}
```

**Stable.** WarningType may gain new variants in future (additive).

#### Migration plan and operations

```go
type OpType int

const (
    CreateTable OpType = iota
    DropTable
    RebuildTable
    AddColumn
    CreateIndex
    DropIndex
    CreateView
    DropView
    CreateTrigger
    DropTrigger
    CreateVirtualTable
    DropVirtualTable
)

func (t OpType) String() string

type Operation struct {
    Type            OpType
    ObjectName      string
    Description     string
    SQL             []string
    Destructive     bool
    RequiresRebuild bool
    LoosensOnly     bool
    DataDependent   bool
}

type MigrationPlan struct { /* unexported fields */ }

func (p MigrationPlan) Operations() []Operation
func (p MigrationPlan) Warnings() []Warning
func (p MigrationPlan) HasDestructiveOperations() bool
func (p MigrationPlan) Empty() bool

type AllowFlags uint32

const (
    AllowRebuild       AllowFlags = 1 << 0
    AllowDestructive   AllowFlags = 1 << 1
    AllowLoosen        AllowFlags = 1 << 2
    AllowDataDependent AllowFlags = 1 << 3
    AllowDropDerived   AllowFlags = 1 << 4   // New in v0.19.0.
    AllowNone          AllowFlags = 0
    AllowAll           AllowFlags = AllowRebuild | AllowDestructive | AllowLoosen | AllowDataDependent | AllowDropDerived
)

type ApplyOptions struct {
    Allow AllowFlags  // Zero is the strictest policy.
}
```

**Stable.** OpType may gain new variants in future (additive).

#### JSON serialization

```go
func ToJSON(plan MigrationPlan) ([]byte, error)
func FromJSON(data []byte) (MigrationPlan, error)
func ParseOpType(s string) (OpType, error)
```

**Stable.** Same JSON wire format (`"version": 1`) as the C API.

#### Error types

```go
*ParseError
*ExtractError
*DiffError
*ApplyError
*DriftError
*DestructiveError
*RebuildError
*BreakingChangeError
*JSONError
```

**Stable.** Each has a `Msg string` field and implements `error`. Use
`errors.As` for type assertions. New error types may be added (additive).

### Cross-language compatibility

The hash serialization format is identical between C and Go. A database
migrated by the C library can be read by the Go library (and vice versa)
without triggering drift detection. This is verified by
`TestCrossLanguageHash` (Go) and `"cross-language hash"` (C++ doctest).

**Stable.**

## Gaps and prerequisites

No known gaps remain. All public API surfaces have documentation, tests, and
runnable Go examples.

**Settling threshold**: ~70 surface items → N=4. v0.14.0 moved
`BreakingChangeError` from a diff-time throw to an apply-time policy gate.
`Diff()` produces a plan whose `RebuildTable` ops carry `data_dependent:
true`; `Apply()` rejects them unless `SQLIFT_ALLOW_DATA_DEPENDENT` is set.
The error type is unchanged; the call-site differs. Two opt-in flags
(`SQLIFT_ALLOW_LOOSEN`, `SQLIFT_ALLOW_DATA_DEPENDENT`) are additive. Later
minors through this snapshot (v0.21.0) added virtual-table ops, richer
apply-error messages, Postgres through `sqlift_db_wrap_exec`, and
`sqlift_schema_hash_v1` and a column's `fill` as additive surface. v0.20.0
also refuses to rebuild a table that has rows for a new column whose DEFAULT
depends on when or where it is evaluated, unless the column has a `fill`, and
a rebuild keeps rowids and the AUTOINCREMENT high-water mark and leaves views
and triggers elsewhere alone (no `DropView`/`CreateView` pairs for them). v0.21.0
adds `sqlift_open_scratch` and runs `sqlift_parse` in a sandboxed scratch
database (additive; DDL that attached a file or loaded an extension is now
refused). Four consecutive minor releases
with no breaking changes are needed before 1.0 eligibility.

## Out of scope for 1.0

- **Rename detection.** By design, sqlift treats disappearing + appearing
  columns as drop + add.
- **Data migration.** sqlift is schema-only; data transforms are the caller's
  responsibility.
- **Cross-database support.** SQLite-only by design.
