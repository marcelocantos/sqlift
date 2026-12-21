# sqlift

release_shipping: gated-push

## Delivery

Owner ships to `master` by gated push (`make gate`, then
`git push origin master`). The gate writes a per-clone tree attestation;
the pre-push hook checks that record instead of rerunning the suites.
Do not open an owner PR. Inbound PRs from others stay. After clone:
`git config core.hooksPath scripts/hooks`.

## Gates

profile: library
override:
  - pr-workflow: skip
  - ci-green: skip

The owner gate is local `make gate`: `cv test` against an ephemeral
Docker Postgres, the same suite under ASan and UBSan, the `cv bundle`
sync check, Go tests and vet, and `cv test` plus Go tests on Ubuntu in
Docker, run on a copy of the tracked files only. Without Docker or `gh`
the Linux stage fails the gate unless `SQLIFT_GATE_SKIP=linux` names it;
the attestation records what ran. `/release` runs that gate. There are
no GitHub Actions workflows.

Declarative schema migration library (SQLite and Postgres). Two files in `dist/`: `sqlift.h` (C-only public header) and `sqlift.cpp` (all implementation). Postgres is wrapped via `sqlift_db_wrap_exec` — the public header does not include libpq.

## Build

```sh
make gate     # owner oracle: see "Gates" above
cv test       # build and run tests (Postgres too if PG* or SQLIFT_PG points at a server)
cv lib        # build static library only
cv sanitize   # build and run tests with ASan/UBSan
cv clean      # remove build artifacts
```

Uses [cv](https://github.com/marcelocantos/cv) as the build tool (`cvfile`). Requires C++23 and system SQLite3. doctest and nlohmann/json are vendored in `vendor/include/`.

## Architecture

The public API is C-only (`extern "C"`) for FFI compatibility. Data interchange is JSON strings. C++ types exist only inside `sqlift.cpp`.

Three core operations exposed via the C API:

1. **`sqlift_parse(ddl)`** -- parse DDL, return schema as JSON
2. **`sqlift_extract(db)`** -- query live DB, return schema as JSON
3. **`sqlift_diff(current_json, desired_json)`** -- pure function, compare two schema JSONs, return migration plan as JSON

Plus one action:

4. **`sqlift_apply(db, plan_json, opts)`** -- execute the plan's SQL. `opts.allow` is a bitmask (`SQLIFT_ALLOW_REBUILD`, `SQLIFT_ALLOW_DESTRUCTIVE`, `SQLIFT_ALLOW_LOOSEN`, `SQLIFT_ALLOW_DATA_DEPENDENT`, `SQLIFT_ALLOW_DROP_DERIVED`, `SQLIFT_ALLOW_ALL`); zero is the strictest policy (additive changes only).

`sqlift_diff()` never touches a database. `sqlift_apply()` runs the whole plan in one savepoint (a failure changes nothing), restores the caller's `foreign_keys` setting, and stores a SHA-256 hash in `_sqlift_state` for drift detection. The stored hash carries a model-version prefix (`v2:`); a stored value without it predates UNIQUE and column-CHECK modelling, is not compared, and is replaced on the next apply.

## Key design decisions

- **C-only public API.** The header is plain C with `extern "C"` guards. All data interchange uses JSON strings. C++ types are implementation-internal.
- **Data-dependent change detection.** `sqlift_diff()` tags rebuild ops with `data_dependent: true` for schema changes whose success depends on existing data: nullable→NOT NULL, adding FK/CHECK constraints to an existing table, new NOT NULL column without DEFAULT.
  `sqlift_apply()` returns `SQLIFT_BREAKING_CHANGE_ERROR` unless `SQLIFT_ALLOW_DATA_DEPENDENT` is set. These are rejected by default because they may succeed on one database instance but fail on another.
- **Virtual tables.** `CREATE VIRTUAL TABLE` is extracted into schema JSON `virtual_tables` (FTS shadow tables with `sql IS NULL` are filtered). Diff treats any module/args change as drop+recreate (`DropVirtualTable` + `CreateVirtualTable`); there is no in-place alter.
- **No rename detection.** A disappearing column + appearing column = drop + add. Always.
- **`raw_sql` excluded from equality.** SQLite doesn't update `sqlite_master.sql` after `ALTER TABLE ADD COLUMN`, so `Table`/`Index` equality is structural only.
- **AddColumn fast path.** If the only change is appending nullable (or NOT NULL + DEFAULT) columns, and every DEFAULT is a literal, use `ALTER TABLE ADD COLUMN` instead of a full rebuild.
- **12-step rebuild.** Any other table modification uses SQLite's recommended rebuild sequence (disable FKs, savepoint, create new table, copy data, drop old, rename, recreate indexes/triggers, FK check, release, re-enable FKs).
- **What the DDL text is read for.** SQLite itself parses the DDL (parse runs it in a `:memory:` database) and the PRAGMAs report columns, keys and UNIQUE constraints. The text is read only for what the PRAGMAs omit: CHECK constraints (table and column level), `GENERATED ALWAYS AS` expressions, constraint names, table options, and an index's column list and `WHERE` clause. That reading goes through `tokenize()`, which skips comments and treats quoted names and string literals as single tokens. Do not add substring searches over raw SQL.
- **Views and triggers across a rebuild.** By default SQLite refuses the rebuild's rename while any view or trigger refers to a missing table. `apply()` turns `legacy_alter_table` on for the plan (and puts it back), so the rename looks at none of them, and the diff leaves them alone. Do not go back to dropping the ones that seem to refer to the table: names differ in case, the reader may be temporary or broken already. A trigger on the rebuilt table is created by the rebuild only, a temporary one by `apply()`, and one on a view that is replaced by phase 8.
- **What else a rebuild carries over.** DROP TABLE forgets the `sqlite_sequence` entry of an AUTOINCREMENT table, and the copy would number the rowids of a table without INTEGER PRIMARY KEY anew; the rebuild SQL keeps both. ANALYZE's statistics for the table are not kept: run ANALYZE again.
- **No logging dependency.** This is a library; the consumer owns logging. Errors are reported via error codes and message strings.

## Diff operation ordering

1. Drop triggers  2. Drop views  3. Drop indexes  4. Table ops (create, rebuild, drop)  5. Virtual table ops (drop then create)  6. Create indexes  7. Create views  8. Create triggers

## File layout

```
dist/
  sqlift.h        # C-only public header (error codes, opaque handle, function declarations)
  sqlift.cpp      # All implementation (C++ types, logic, C wrapper)
  sqlift-agents-guide.md # Quick-start guide for AI coding agents
cvfile            # cv build file
tests/            # doctest suites (8 files, 176 tests) using C API with JSON
  test_helpers.h  # Test utilities (RAII wrappers, JSON convenience functions)
docs/guide.md     # Concepts and workflows
docs/reference.md # Complete API reference
go/sqlift/        # Go module — cgo wrapper
  sqlift.cpp      # Copy of dist/sqlift.cpp (kept in sync by `cv bundle`)
  sqlift.h        # Copy of dist/sqlift.h (kept in sync by `cv bundle`)
  include/nlohmann/json.hpp # Copy of vendored nlohmann/json (kept in sync by `cv bundle`)
```

## Go module bundling

The Go module at `go/sqlift/` bundles its own copies of `sqlift.cpp`,
`sqlift.h`, and the vendored `nlohmann/json.hpp`. This is intentional:
cgo compiles `sqlift.cpp` directly as part of the package build, so
downstream Go consumers can `go get` and build without any separate
`cv lib` step.

**dist/ is the source of truth.** When you edit `dist/sqlift.cpp`,
`dist/sqlift.h`, or `vendor/include/nlohmann/json.hpp`, run `cv bundle`
to refresh the copies under `go/sqlift/`, then commit the result.
`make gate` asserts the copies are in sync (`cv bundle`, then `git diff`).

## TODOs

Tracked in `docs/TODO.md`.

## Testing

All tests use the C API with JSON interchange. Tests run in-memory (`:memory:` databases), no filesystem artifacts. Test files:

- `test_parse.cpp` -- parsing DDL, checking schema JSON
- `test_extract.cpp` -- extracting schema from live DB via C API
- `test_diff.cpp` -- diffing two schema JSONs
- `test_apply.cpp` -- applying plan JSON, destructive guard, drift detection
- `test_json.cpp` -- JSON validation, round-trips, and error cases
- `test_roundtrip.cpp` -- end-to-end parse/diff/apply/extract cycles
- `test_virtual.cpp` -- CREATE VIRTUAL TABLE parse/extract/diff/apply, shadow-table filter, hash snapshots
- `test_postgres.cpp` -- live Postgres extract / parse-on / diff / apply (skips without libpq or a server)
