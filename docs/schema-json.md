# JSON schema files

Store package schemas in `sql/schema.json` (or named files under `sql/`).
The standalone examples package keeps its schema in `sql/`. Core tests use `tests/sql/`. Resolve paths relative to
`[info script]`, and include `sql/` when installing a package.

```tcl
# In a package's top-level Tcl script.
set schema [file join [file dirname [info script]] sql schema.json]
::tpersist::db_apply_schema $connection $schema
```

The loader uses `tjson 1.0.27` or newer. It never evaluates schema text as Tcl or
accepts SQL expressions as defaults. See the runnable
[example](https://github.com/jerily/tpersist-examples/blob/main/07_json_schema.tcl) and its
[schema](https://github.com/jerily/tpersist-examples/blob/main/sql/users.json).

## Format version 1

```json
{
  "version": 1,
  "tables": [
    {
      "name": "users",
      "columns": {
        "id": {"type": "integer", "primary_key": true, "auto_increment": true},
        "email": {"type": "varchar", "length": 255, "not_null": true}
      },
      "indexes": [
        {"name": "users_email", "columns": ["email"], "unique": true}
      ]
    }
  ]
}
```

`version` identifies the **file format**, not a database migration revision.
Only version `1` is supported. Add tables or indexes to the file and reapply it
without changing this number. There is no migration ledger.

| Field | Meaning |
|---|---|
| `tables` | Required array; tables are created in file order. |
| Table `name`, `columns` | Required name and object mapping column names to specifications. |
| Table `schema` | Optional SQL schema/database name, separate from `name`. |
| Table `primary_key` | Optional array of column names for a composite key. |
| Table `unique` | Optional array of column-name arrays. |
| Table `foreign_keys` | Optional array of foreign-key objects. |
| Table `indexes` | Optional array of indexes on this table. |
| Table `virtual` | Optional object mapping full-text field names to their definitions. |
| Index `name`, `columns` | Required name and ordered array of column names. |
| Index `unique` | Optional boolean, default `false`. |
| Index `descending` | Optional array naming indexed columns to sort descending. Others ascend. |

Column specifications use the [DDL API's types and options](api.md#schema-definitions).
`type` is required. Flags (`primary_key`, `not_null`, `unique`, `auto_increment`)
are JSON booleans; `length`, `precision`, and `scale` are integer numbers.

A column can declare a `check` string. For example, a temperature reading can use
`{"type":"integer","check":"reading >= -50 AND reading <= 150"}`. The expression
parser accepts comparisons, `AND`, `OR`, `NOT`, `IN` / `NOT IN`, and
`IS NULL` / `IS NOT NULL` on the column and literal values. The DDL compiler
quotes identifiers and literals for the selected dialect. A nullable column can
satisfy a check with SQL UNKNOWN; use `not_null` to require a value.

SQLite, PostgreSQL and MySQL 8.0.16 or later enforce checks. A check on a newly
added column is included in its DDL. Changing a check on an existing column
requires a migration. PostgreSQL, SQLite, and MySQL JSONL exports preserve one
user-defined check per column when the predicate fits the expression grammar
above. tpersist recreates its own string-length checks during restore.

Use `text` for up to 65,535 UTF-8 bytes and `varchar` with an explicit character
length for indexed strings. Primary keys, unique keys, foreign keys, and
ordinary indexes share a 3,072-byte budget per key. Each `varchar` character
reserves four bytes, so two `varchar(384)` columns fit together in one key.
Full-text fields can still index `text`. Existing tables that use `text` in
ordinary keys require an explicit migration before portable backup.

For pre-existing SQLite or PostgreSQL databases, `db_connect -legacy_keys true`
allows keys on unbounded text or binary columns and keys over the MySQL byte
budget. This applies to the selected connection's schema application, index
creation and JSONL operations. The database still enforces its own limits.
Use `db_read_schema filename -legacy_keys true` to inspect such a schema
separately. The default remains strict and MySQL rejects this connection option.

A foreign key has `columns`, `table`, and `referenced_columns`; optional
`on_delete` and `on_update` use the existing DDL action names. Its `table` may be
a string or `{"name": "users", "schema": "public"}`. List referenced tables
first. SQL schemas/databases themselves must already exist.

Defaults are literals, with their SQL type taken from the column:

- `null` produces SQL NULL; an omitted default produces no DEFAULT clause.
- Text, varchar, date, and timestamp defaults are strings; booleans use `true`/`false`.
- Integer/bigint defaults accept numbers or numeric strings. Use strings for
  integers outside ±9007199254740991; larger JSON numbers are rejected to avoid
  rounding in `tjson`.
- Decimal defaults must be strings, such as `"1234567890.12"`, to preserve precision.
- Real/double defaults accept numbers or numeric strings. Binary defaults support
  only `null`.

Unknown fields, duplicate object fields, duplicate table/index names, invalid
constraints, and unsupported versions are rejected. Use schema-wide unique
index names for portability.

## Procedures

`db_read_schema filename` reads UTF-8 JSON and returns a dictionary with:

- `version`: `1`.
- `tables`: validated `db_define_table` dictionaries, in file order.
- `indexes`: dictionaries with `name`, `table`, `columns`, `unique`, and `descending`.

Reading does no database work. Pass a returned table to `db_schema_sql` to inspect
its base-table DDL for a selected dialect. `db_create_table` and `db_apply_schema`
also install the management objects for declared full-text fields.

`db_apply_schema connection filename ?-additive boolean? ?-prefix name?` validates every definition for the connection's
dialect, then invokes `db_create_table` for all tables and `db_create_index` for
all indexes. It returns an empty result on success. SQLite and PostgreSQL use
`IF NOT EXISTS`; MySQL checks `information_schema.statistics` for existing indexes.
These catalog reads do not trigger autobegin.

Use the same prefix on installation and execution to address the same tables.
For example, `-prefix north` maps a table named `teams` to `north__teams`.
Named indexes and foreign-key targets use the same mapping. Additive checks
inspect the selected physical tables.

`-additive` defaults to `false`: only missing tables and indexes are created.
Set it to `true` to add missing columns to existing tables from the same JSON file:

```tcl
::tpersist::db_apply_schema $connection $schema -additive true
```

Column additions are validated before any DDL and run before index creation.
Existing ordinary columns and indexes keep their definitions. New columns may be nullable or have a literal default.
A new NOT NULL column requires a non-null default. Adding primary-key, identity,
inline UNIQUE, or foreign-key columns requires a migration; a separate named
unique index is supported. These limits apply only to existing tables.

Concurrent additive applications must be serialized by the caller. Database errors propagate, and earlier DDL may have succeeded.
For atomic application on SQLite/PostgreSQL, wrap the call in `db_transaction`.
MySQL requires no active transaction and concurrent schema application should be
serialized by the caller.

Malformed JSON raises `TPERSIST JSON`; invalid file structure raises
`TPERSIST SCHEMA`. Existing DDL validation and database errors retain their categories.

## Full-text fields

This table indexes its title and description as one searchable document.

```json
{
  "version": 1,
  "tables": [{
    "name": "products",
    "columns": {
      "id": {"type": "integer", "primary_key": true},
      "title": {"type": "varchar", "length": 200},
      "description": {"type": "text"}
    },
    "virtual": {
      "search": {"type": "fulltext", "document_id": "id", "columns": ["title", "description"]}
    }
  }]
}
```

Every full-text field requires an explicit, stable integer document ID in all three
databases. Declare an `integer` or `bigint` single-column primary key, or a
separate `not_null`, single-column unique key. On SQLite, declare `not_null`
explicitly for a `bigint` primary key. A table with a business key can supply a
separate integer ID. Allocate each ID to one document and keep it across edits.
For an existing table that lacks such a key, populate and constrain the ID
before applying the full-text declaration.
The source list must contain distinct, existing `text` or `varchar` columns.
SQL NULL contributes empty text. A table can declare several search fields.

Use a UTF-8 database with SQLite FTS5 or PostgreSQL, or InnoDB with
`utf8mb4` source columns on MySQL 8. SQLite search tables require ordinary
rowid tables and reserve `_rowid_`. The `__tpfts_` namespace is reserved
for implementation objects. Use the declared spelling of table and virtual
field names and apply the same table prefix when running a query.

Schema application builds each new index over existing documents. SQLite
uses FTS5, a view mapping the current row to its declared document ID, and
write triggers. External SQLite connections using `INSERT OR REPLACE` must
enable `PRAGMA recursive_triggers = ON`, as tpersist connections do.
PostgreSQL maintains a stored `tsvector` with a GIN index. MySQL maintains
an invisible stored text column with a single-column `FULLTEXT` index.
InnoDB makes full-text changes searchable at commit.

Reapplying a healthy definition avoids a rebuild. Ordinary application reports
a changed or incomplete installed field. With `-additive true`, the declarations
for **each table present in the file** are authoritative. Changing the source
list rebuilds that field, removing a declaration drops its search objects, and
omitting `virtual` removes all managed search fields on that table. Base rows
are retained. `db_drop_table` also cleans up the table's full-text objects.
`tpersist` records ownership per physical schema and table and reports conflicts
with unrelated objects. SQLite and PostgreSQL rebuild transactionally. MySQL
records its progress so a failed apply can be retried with the same schema.

See the [query example](api.md#full-text-search).

## Future migrations

Reserve `sql/migrations/` for ordered migration files, such as
`0002_rename_profile_column.json`, covering renames, type changes, constraint
changes, drops, and data backfills. A future migration runner should record
applied migrations in the database. This release does not execute migration
files; `version: 1` continues to identify the schema file format.
