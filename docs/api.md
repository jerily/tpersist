# API reference

```tcl
package require tpersist 0.1
namespace import ::tpersist::db_*
```

Importing is optional. Every public command is also available with its full
`::tpersist::db_` name. Import into an application namespace or import individual
commands when appropriate. Connections are opaque handles passed as arguments;
there are no public instance commands.

## Statements and expressions

Statements and expression nodes are native Tcl dictionaries. Every builder
returns a new value; the input value remains reusable. There is no statement
destructor and no connection is needed to build or compile a statement.

| Command | Result |
|---|---|
| `db_select table ?-columns columnList?` or `db_select table -expr text` | SELECT, with `*` as the default projection |
| `db_select -expr text` or `db_select -columns expressionList` | SELECT a projection without FROM, including a constant seed for recursion |
| `db_insert table` | INSERT; no assignments means a default-values insert |
| `db_update table` | UPDATE; requires assignments before compilation |
| `db_delete table` | DELETE |
| `db_table name ?-schema schema? ?-as alias?` | Table reference |
| `db_col name ?-table qualifier?` | Column reference |
| `db_star ?table?` | Wildcard projection |
| `db_value value ?-type type?` | Bound literal value |
| `db_param name ?-type type?` | Named parameter supplied when compiling or executing |
| `db_null` | SQL NULL expression |
| `db_expr text` | Parse one SQL-style expression into the same dictionary nodes |

A statement's `table` argument accepts a table name, a `db_table` reference, or
a `db_define_table` definition. SELECT projection lists accept column names or
expression nodes. Use separate schema/table components and table qualifiers;
`db_col a.b` is the single identifier `"a.b"`, not `"a"."b"`.

All expression operands below must be expression nodes. Ordinary strings never
become raw SQL. Constructors may defer detailed validation to compilation.

| Commands | Arguments |
|---|---|
| `db_eq`, `db_ne`, `db_lt`, `db_le`, `db_gt`, `db_ge`, `db_like` | `left right` |
| `db_match`, `db_match_score` | `virtualColumn queryValueOrParameter` |
| `db_add`, `db_sub`, `db_mul`, `db_div` | `left right` |
| `db_and`, `db_or` | `expression ?expression ...?` |
| `db_coalesce` | `firstExpression secondExpression ?expression ...?` |
| `db_not`, `db_is_null`, `db_is_not_null` | `expression` |
| `db_in`, `db_not_in` | `expression expressionList` |
| `db_asc`, `db_desc` | `expression` (ORDER BY only) |
| `db_alias` | `expression name` (projection only) |
| `db_count` | `?expression?` (defaults to `*`) |
| `db_sum`, `db_avg`, `db_min`, `db_max` | `expression` |

`db_in` takes a list of expressions, not one bound list. Empty IN compiles to
false and empty NOT IN to true. SQL's normal three-valued NULL logic applies;
use `db_is_null`, not `db_eq ... [db_null]`.

## Expression strings

`db_expr` parses one expression into ordinary builder dictionaries. An explicit
`-expr` option parses strings directly in statement commands:

```tcl
set query [db_select users -expr {id, name, age + 1 AS next_age}]
set query [db_where $query -expr {age >= :minimum AND active = TRUE}]
set query [db_order_by $query -expr {age DESC, name ASC}]
set result [db_execute $connection $query -params {minimum 18}]
```

| Form | Parsed context |
|---|---|
| `db_where statement -expr text` | One predicate |
| `db_having statement -expr text` | One predicate |
| `db_join statement table -expr text ?-type inner\|left?` | One ON predicate |
| `db_select table -expr text` | Comma-separated projections, including `AS` aliases and `*` |
| `db_returning statement -expr text` | Comma-separated returned projections |
| `db_order_by statement -expr text` | Comma-separated expressions, optionally followed by `ASC` or `DESC` |
| `db_group_by statement -expr text` | Comma-separated grouping expressions |

These forms have the same additive behavior as their dictionary counterparts.
Choose either `-expr` or the existing arguments within one call; subsequent calls
can freely mix both interfaces. `db_select -expr` replaces the `-columns` option
for that call. The optional OO layer forwards the same options, for example
`$adults where -expr {age >= 18}`.

Supported syntax includes `MATCH`, `=`, `!=`, `<>`, `<`, `<=`, `>`, `>=`, arithmetic
`+ - * /`, unary signs, parentheses, `AND`, `OR`, `NOT`, `LIKE`, `NOT LIKE`,
`IN`, `NOT IN`, `IS NULL`, and `IS NOT NULL`. Functions are limited to `COUNT`,
`SUM`, `AVG`, `MIN`, `MAX`, `COALESCE`, and `MATCH_SCORE`. `COUNT(*)` is supported. Empty IN lists follow
the builder's true/false rules. Aliases require explicit `AS`.

`COALESCE` returns the first non-NULL argument, or SQL NULL when all arguments
are NULL. Supply two or more expressions of compatible types. For example,
`db_expr {COALESCE(nickname, name, 'Anonymous')}` is equivalent to
`db_coalesce [db_col nickname] [db_col name] [db_value Anonymous -type text]`.

Precedence, from strongest to weakest, is unary signs, multiplication/division,
addition/subtraction, comparisons/IN/LIKE/IS NULL, NOT, AND, OR. Arithmetic of
the same precedence associates left. Parentheses override precedence. Chained
comparisons such as `a < b < c` are rejected; write `a < b AND b < c`.

Keywords and function names are case-insensitive; identifier and parameter names
retain their spelling. Unquoted identifiers and parameter names use ASCII letters
or underscore followed by letters, digits, or underscores. Quote identifiers
containing spaces, Unicode, or reserved words with double quotes or backticks.
Double the enclosing quote inside an identifier. Qualified columns use
`table.column`; schema qualification is still configured through `db_table`.

Single quotes delimit text values, with `''` representing a literal quote.
Backslashes are literal characters, not SQL escape sequences. Integer literals
use decimal notation even with leading zeroes and must fit signed 64-bit values.
Fractional and exponent literals retain their exact text and use the `decimal`
parameter type. TRUE/FALSE use `boolean`. Named `:parameters` use `auto`; use
`db_param -type` in the builder interface when an explicit parameter type is
needed. NULL becomes the existing NULL expression.

Literals are bound parameters, never inserted as raw SQL. Use Tcl braces around
expression strings to avoid Tcl substitution before the command runs, and pass
application data through `:parameters`. The parser never evaluates Tcl or SQL.
It rejects comments, semicolons, full statements, unsupported functions, and
syntax outside this subset. Parse errors have an `-errorcode` of
`TPERSIST PARSE position` and report a one-based Tcl character position.
Nesting and generated tree depth are bounded to protect the native stack.

For assignments, continue using dictionaries, optionally with parsed values:

```tcl
set update [db_values [db_update users] \
    [dict create age [db_expr {age + 1}]] -expressions]
```

Standalone `db_expr` accepts a single expression, including an optional alias or
sort direction for later use in an appropriate context. It does not accept a
comma-separated list; projection/order/group commands handle those lists through
`-expr`. Without `-expr`, existing strings remain literal column names or the
existing dictionary arguments, with no implicit parsing.

## Full-text search

Use `MATCH` to filter and `MATCH_SCORE` to project relevance. Both take the
declared virtual field and a bound natural-language query. Higher scores
rank first. Add a unique tie-breaker for deterministic ordering.

```tcl
set stmt [db_select [db_table products -as p] -expr {
    p.id, p.title, MATCH_SCORE(p.search, :q) AS relevance
}]
set stmt [db_where $stmt -expr {p.search MATCH :q}]
set stmt [db_order_by $stmt -expr {relevance DESC, p.id ASC}]
set stmt [db_limit $stmt 20]
db_execute $connection $stmt -params [dict create q {linen jacket}]
```

An unqualified field refers to the statement's base table. Qualify fields from
joins using their table name or alias. Ordinary filters, pagination, and the
optional OO API work with the same statement. `db_compile $stmt -dialect mysql`
can compile it offline using only the statement. All search inputs use bindings.
A parameter used in both `MATCH` and an ordinary comparison gets a separate
binding for its search representation.

Queries match any indexed word. Punctuation separates terms. Quotation marks,
minus signs, and the word `OR` have no operator meaning in user input. Empty,
NULL, and punctuation-only input match zero documents. The score for a miss
is zero. SQLite uses inverted-sign BM25, PostgreSQL uses `ts_rank` with the
`pg_catalog.simple` configuration, and MySQL uses natural-language relevance.
Each engine applies its tokenizer and stopword rules. Use the score to order
results within one query. See the [full-text schema declaration](schema-json.md#full-text-fields).

For supplementary Unicode characters such as emoji or historic scripts, use
Tcl 9 with current TDBC server drivers. Older Tcl 8.6 drivers can send
surrogate bytes when binding strings to PostgreSQL or MySQL. This affects
ordinary text writes as well as searches.

## Additive composition

| Command | Behavior |
|---|---|
| `db_where statement predicate` | Appends with AND; SELECT, UPDATE, DELETE |
| `db_having statement predicate` | Appends with AND; SELECT |
| `db_order_by statement expression ?expression ...?` | Appends sort expressions; SELECT |
| `db_group_by statement expression ?expression ...?` | Appends grouping expressions; SELECT |
| `db_join statement table predicate ?-type inner\|left?` | Appends a join; SELECT |
| `db_limit statement count` | Replaces limit; nonnegative signed 64-bit integer |
| `db_offset statement count` | Replaces offset; nonnegative signed 64-bit integer |
| `db_distinct statement boolean` | Sets DISTINCT; SELECT |
| `db_insert_rows insertStatement rowDictionaries ?-expressions?` | Inserts multiple rows in a single VALUES clause |
| `db_values statement dictionary ?-expressions?` | Merges assignments; INSERT, UPDATE |
| `db_on_conflict statement columnList assignments ?-expressions?` | INSERT conflict target and update assignments; SQLite/PostgreSQL |
| `db_returning statement expression ?expression ...?` | Appends projections; INSERT, UPDATE, DELETE |
| `db_clear statement clause` | Removes a clause |

ORDER BY, GROUP BY, and RETURNING also accept column names as shorthand for
`db_col`. For `db_values`, dictionary values are ordinary bound data by default.
With `-expressions`, every value must be an expression node:

```tcl
set insert [db_values [db_insert users] {name Alice age 30}]
set update [db_values [db_update users] [dict create \
    age [db_add [db_col age] [db_value 1 -type integer]] \
    note [db_null]] -expressions]
```

Repeated assignment keys replace their earlier values. Supported `db_clear`
clauses are `where`, `having`, `order_by`, `group_by`, `returning`, `limit`,
`offset`, `distinct`, `values`, `insert_select`, `joins`, `on_conflict`, and `with`. Clearing `with` also removes its recursive flag. Removing a filter from UPDATE or
DELETE allows all rows to be affected, following ordinary SQL semantics.

Use `db_scalar selectStatement` inside a SELECT expression. Its source must
project one explicit column. Qualify outer references using table aliases.
Use `db_insert_rows` for a nonempty list of nonempty dictionaries with the
same keys. Column order follows the first dictionary. Each value is bound
as data unless you supply `-expressions` and use expression nodes for every
field (including `db_null` for SQL NULL). Choose a batch size within your
database's parameter limit. Use a returned key to correlate generated IDs
because the order of returned rows can vary.

```tcl
set cities [db_insert_rows [db_insert cities] {{code 001 name London} {name Paris code 002}}]
set query [db_returning $cities id code]
```

The insert sources `db_values`, `db_insert_rows` and `db_insert_select`
are mutually exclusive. Use `db_clear $statement rows` to remove a batch.

Use `db_insert_select insertStatement targetColumns selectStatement` to copy
rows in one statement. List the target identifiers and the same number of
explicit source expressions in matching order. Both forms share the enclosing
statement's dialect, table prefix and parameter bindings.

```tcl
set latest [db_select prices -columns amount]
set latest [db_where $latest -expr {item_id=i.id}]
set latest [db_limit [db_order_by $latest -expr {effective_at DESC}] 1]
set source [db_select [db_table items -as i] -columns [list id [db_alias [db_scalar $latest] price]]]
set copy [db_insert_select [db_insert price_snapshot] {item_id price} $source]
```

## Common table expressions and unions

| Command | Result |
|---|---|
| `db_cte name query ?-columns names?` | A named SELECT definition with an optional list of output names |
| `db_with query cteList ?-recursive?` | A SELECT with the supplied ordered definitions, replacing any previous WITH clause |
| `db_union leftSelect rightSelect ?-all?` | A compound SELECT. UNION removes duplicate rows and UNION ALL retains them. |

Use the CTE name as a table in later definitions and in the consuming query.
Each definition has its own SELECT scope. A schema-qualified table always
selects a physical table. A table prefix applies to physical tables inside
all definitions, while CTE references keep their declared names.

```tcl
set adults [db_where [db_select users -expr {id, name}] -expr {age >= 18}]
set query [db_with [db_select adults -expr {name}] [list [db_cte adults $adults]]]
set rows [dict get [db_execute $connection [db_order_by $query name]] rows]
```

With `-recursive`, a definition may combine an anchor SELECT and a recursive
SELECT with `db_union`. The recursive SELECT can read the definition once,
directly in FROM or an inner join, including the base table of a left join.
Other definitions in the same list can be ordinary CTEs. The database handles
the iteration and applies its recursion limits. Choose a terminating predicate
for UNION ALL, including when traversing data that may contain cycles.

```tcl
set seed [db_select -expr {1}]
set step [db_select numbers -expr {n + 1}]
set step [db_where $step [db_lt [db_col n] [db_param stop -type integer]]]
set numbers [db_cte numbers [db_union $seed $step -all] -columns {n}]
set query [db_with [db_select numbers -columns n] [list $numbers] -recursive]
set page [db_limit [db_offset [db_order_by $query n] 1] 3]
db_execute $connection $page -params {stop 5}
```

The example returns 2, 3, and 4. All definitions, union operands and the outer
SELECT share the normal parameter bindings. Explicit parameter types are
especially useful when comparing against computed columns on SQLite.

The compiler checks known projection widths across a union and against
declared CTE column lists. A wildcard can leave the width for the database
to determine. CTE names must be distinct within their list, fit in 63 bytes
and avoid the reserved `__tpfts_` prefix. Forward references and mutual
recursion are rejected. Keep aggregate, grouping and sorting operations on
recursive results in the consuming SELECT for portability.

Apply `db_order_by`, `db_limit` and `db_offset` to a compound SELECT to
sort and page the combined result. A SELECT with its own clauses can also
be passed as an operand. Use ordering or filters on each arm for behavior
specific to that arm.

## Compilation and parameters

```tcl
db_compile statement ?-dialect sqlite|postgresql|mysql? ?-params dictionary? ?-nulls names? ?-prefix name?
```

SQLite is the default dialect. Compilation returns:

| Key | Meaning |
|---|---|
| `sql` | Dialect SQL with TDBC named placeholders such as `:p1` |
| `params` | Placeholder-to-value dictionary for TDBC |
| `types` | Placeholder-to-type dictionary, including unbound/NULL parameters |
| `required` | Names of parameters that still need values |
| `dialect` | Dialect used to compile |

Parameter names are logical application names; generated placeholders are an
implementation detail. Repeated occurrences of a named parameter share a binding
and must declare the same type. Unused bindings and bindings listed in both
`-params` and `-nulls` are errors. Compilation can leave named parameters
unresolved for inspection; execution requires all of them to be supplied.

`-nulls` explicitly binds named parameters to SQL NULL. They are omitted from
the final TDBC value dictionary. Missing application parameters are errors, so
they cannot silently become NULL. No caller variables are used as bindings.

Supported value types are `auto` (default), `text`, `integer`, `bigint`, `real`,
`double`, `boolean`, `binary`, `decimal`, `date`, and `timestamp`.

- `auto` passes the native Tcl value to TDBC without guessing a type from its
  spelling. Use an explicit type when the distinction matters.
- `integer` and `bigint` validate the signed 64-bit range. The database column
  can impose a narrower range.
- `real` and `double` require finite floating-point values.
- `text` keeps strings such as `00123` as text. `binary` uses Tcl byte arrays.
- `decimal` preserves the bound text. PostgreSQL uses a NUMERIC cast; MySQL
  uses DECIMAL(65, scale), with scale derived from the supplied value, and binds
  it as text to avoid driver rounding. MySQL values exceeding 65 digits of
  precision or 30 fractional digits are rejected. An unresolved or NULL MySQL
  decimal parameter uses scale 30; execution recompiles with supplied values.
  SQLite does not guarantee exact DECIMAL storage under numeric affinity;
  use TEXT when exact decimal text is required.
- PostgreSQL also casts explicit integer and floating-point expression
  parameters before preparation, so column inference cannot narrow their types.
- `date` and `timestamp` are passed as text with TDBC type hints; the backend
  validates their formats.

Identifiers are quoted separately from values. This API deliberately has no
raw SQL expression constructor. Dialect differences include quoting, pagination,
empty INSERT syntax, schema types, generated keys, and RETURNING availability.

## Table prefixes

Pass the same `-prefix` to schema and statement commands to use a separate set of
physical tables in one database schema. For example, both calls below use
`north__members` as the physical name for `members`.

```tcl
db_apply_schema $db members.json -prefix north
set query [db_where [db_select members] -expr {members.id = :id}]
db_execute $db $query -params {id 42} -prefix north
```

Each call chooses its prefix independently. Omitting the option or passing an
empty string uses the original names. A nonempty prefix consists of lowercase
ASCII letters or digits, optionally separated by single underscores. The compiler
quotes each resulting identifier. In every dialect, the complete prefixed name
(`prefix__name`) may use up to 63 bytes in Tcl's string representation.
The logical schema and statement dictionaries can be reused with another prefix.

The mapping applies to tables, joins, foreign-key targets, and explicitly named
indexes. Schema names, column names, aliases and bound values keep their original
meaning. Reserve physical names beginning with `prefix__` for that table set.
Row ownership and access checks still belong to the caller.

## Connections and results

```tcl
db_connect_config {db_dialect sqlite sqlite_path app.sqlite}
db_connect_config {db_dialect postgres postgresql {-host localhost -database app -user app}}
db_connect_config {db_dialect mysql mysql {-host localhost -database app -user app}}
db_connect -database app.sqlite ?-autobegin boolean? ?driverOptions...?
db_connect -dialect postgresql -database app ?driverOptions...?
db_connect -dialect mysql -database app ?driverOptions...?
db_disconnect connection
db_execute connection statement ?-params dictionary? ?-nulls names? ?-prefix name?
db_foreach_row connection rowVariable statement ?-params dictionary? ?-nulls names? ?-prefix name? ?-columnsvariable varName? script
```

The dictionary API opens an autocommit connection and accepts `postgres` or
`postgresql` for the PostgreSQL adapter. The option-based API retains its
`-autobegin true` default. Both return the same kind of connection handle.

Opening a connection loads `tpersist-sqlite`, `tpersist-postgresql`, or
`tpersist-mysql`. Each package exports `connection_options config` and `connect options` in its own namespace
(`::tpersist_sqlite`, `::tpersist_postgresql`, or `::tpersist_mysql`). The first command reads its settings from the supplied configuration dictionary.
The second takes those driver options and returns an open TDBC connection owned by the caller. The adapter can also be used directly. When called through the core,
`tpersist` wraps that connection and closes it on `db_disconnect`.

Driver options such as `-host`, `-port`, `-user`,
`-password`, `-timeout`, and `-isolation` are forwarded; support depends on the
driver. `-password` is translated to MySQL's `-passwd`. SQLite requires a
filename or `:memory:` and enables foreign-key enforcement on connection.

Execution always uses the connection's dialect. Handles belong to one
interpreter and must not be shared between interpreters or threads. Closing a
connection rolls back uncommitted work. TDBC objects are also cleaned up when
their interpreter is deleted.

`db_execute` returns a dictionary with:

- `columns`: ordered names reported by the driver.
- `rows`: a list of dictionaries keyed by column name.
- `rowcount`: affected-row count for writes when the driver knows it, otherwise
  `-1`. SELECT always returns `-1`; use `llength` on `rows` for fetched rows.

SQL NULL has no key in a row dictionary. Empty strings retain their keys with
an empty value. Duplicate reported column names raise an error; give projections
unique names with `db_alias`.

`db_foreach_row` assigns each row in the caller's scope and returns the number
of rows visited, including a row whose body invokes `break`. It supports Tcl
`break`, `continue`, `return`, and errors, and closes results/statements on every
exit. It avoids building another result list in tpersist; underlying TDBC drivers
may buffer all rows themselves. Use `-columnsvariable names` to receive the
ordered column names in the caller’s scope. They are available to the row
script and after iteration, including when the driver reports columns for an
empty result.

The SQLite TDBC driver may report no column names for a query returning no rows.
In that case `columns` is empty, while `rows {}` still represents a successful
empty query. Older SQLite driver combinations use a Unicode replacement character
as a NULL sentinel; use a recent SQLite Tcl/TDBC combination for lossless text
containing that character. These are driver limitations, not JSON conversions.

## Atomic counters

`db_increment connection table keys column ?-initial dictionary? ?-types dictionary? ?-prefix name?`
inserts a counter at 1 or atomically increments it, returning this operation's
value. `keys` is a nonempty dictionary identifying a PRIMARY KEY or UNIQUE
constraint. Its columns must be non-null. The counter must be a non-null integer.
`-initial` supplies insert-only values such as expiry; existing values stay intact.
`-types` optionally specifies parameter types by column name. All data is bound.

```tcl
set count [db_increment $db limits {tenant example id bucket-123} hits \
    -initial {expires 1800000000} -types {tenant text id text expires bigint}]
```

SQLite (3.35+) and PostgreSQL use targeted `ON CONFLICT ... DO UPDATE ... RETURNING`.
MySQL uses a transaction with a targeted UPDATE, an INSERT if absent, and a SELECT
while holding the row lock. It handles concurrent first inserts without updating
rows that conflict on unrelated unique constraints. MySQL requires transactional
tables (InnoDB). Caller transactions and autobegin remain in control of commit;
serialization failures inside a caller transaction must be retried by the caller.
When it owns the transaction, the MySQL implementation retries deadlocks up to
three attempts. Other constraint errors propagate normally. For counters, prefer
a table whose unique constraint is just the selected key.

The lower-level `db_on_conflict` builder accepts bound values or expression nodes
with `-expressions`; an empty assignments dictionary means `DO NOTHING`. It is
rejected for MySQL because `ON DUPLICATE KEY UPDATE` cannot specify the same
conflict target. Use `db_increment` for portable counter semantics.

## Transactions

```tcl
db_begin connection
db_commit connection
db_rollback connection
db_transaction connection script
db_savepoint connection name
db_rollback_to connection name
db_release connection name
```

By default, statement execution starts a transaction if none is active. Reads
also start one. Commit or roll back explicitly, or use `db_transaction` to make
the scope explicit. `-autobegin 0` retains the driver's normal behavior outside
an explicitly managed transaction.

`db_transaction` runs the script in the caller's scope. A successful completion,
plain `return`, `break`, or `continue` commits. Errors and nonstandard return
codes roll back. `return -code error` is also a failure and rolls back. Commit
errors trigger rollback attempts, preserving the original error information.

If a transaction is already active, `db_transaction` creates a savepoint and
commits/releases only that nested scope. It does not commit the surrounding
transaction. Explicit savepoints must be released or rolled back in reverse
creation order. Rolling back to a savepoint leaves it active until release.
Do not manually commit/roll back the enclosing connection inside a managed
`db_transaction` body.

Schema commands do not start automatic transactions. They participate in an
existing transaction on SQLite and PostgreSQL. MySQL schema commands reject an
active transaction because DDL can commit implicitly. MySQL tables created by
tpersist use InnoDB; transactional behavior of pre-existing tables still depends
on their storage engine.

## Schema definitions

```tcl
db_define_table name columnDictionary ?-schema schema? ?-primary_key names? ?-unique columnLists? ?-foreign_keys definitions? ?-virtual fieldDictionary?
db_schema_sql definition ?-dialect sqlite|postgresql|mysql? ?-prefix name?
db_create_table connection definition ?-if_not_exists boolean? ?-prefix name?
db_drop_table connection table ?-if_exists boolean? ?-prefix name?
db_create_index connection name table columns ?-unique boolean? ?-if_not_exists boolean? ?-descending names? ?-prefix name?
db_read_schema filename
db_apply_schema connection filename ?-additive boolean? ?-prefix name?
```

Each column specification is a dictionary with required `type`. Supported schema
types are `integer`, `bigint`, `real`, `double`, `text`, `varchar`, `blob`,
`binary`, `boolean`, `decimal`, `date`, and `timestamp`.

A column’s optional `check` is a SQL-style predicate string, for example
`level {type integer check {level IN (1, 2, 3)}}`. Only references to the declared
column and literals can be used as operands. MySQL enforcement requires 8.0.16+.

Other optional fields are `primary_key`, `not_null`, `unique`, `auto_increment`,
`default`, `length`, `precision`, and `scale`. Flags are booleans. VARCHAR requires
a `length` of 1–16,383 characters. A row containing several large columns can
also reach MySQL's row-size limit. TEXT holds up to 65,535 UTF-8 bytes. SQLite
databases using these TEXT declarations must use UTF-8 encoding.

Use VARCHAR for indexed strings. Each ordinary index, primary key, unique key
and foreign key has a 3,072-byte budget across its columns, based on InnoDB
with 16 KiB pages and four bytes per VARCHAR character. Smaller InnoDB pages
impose smaller limits. Unbounded binary columns are also ineligible as keys.
Full-text declarations accept both TEXT and VARCHAR.

DECIMAL accepts precision 1–65 and a scale no greater than
precision. Defaults must be literal `db_value` or `db_null` expressions; binary
defaults and arbitrary default SQL are not supported. Defaults are compiled as
escaped SQL literals because DDL cannot generally bind them.

`auto_increment` requires a single integer primary key with no default. SQLite
requires the exact type `integer`; PostgreSQL uses an identity column and MySQL
uses AUTO_INCREMENT. Composite primary keys may be declared with multiple column
flags or the table's `-primary_key`, but not both forms together.

`-unique` is a list of column-name lists. Each foreign-key definition has
`columns`, `table`, and `referenced_columns`, plus optional `on_delete` and
`on_update` actions: `cascade`, `restrict`, `no action`, `set null`, or
`set default`. MySQL rejects `set default`. MySQL also rejects
`db_create_index ... -if_not_exists 1`.

JSON schemas are versioned files stored under `sql/`. `db_read_schema` validates
and returns table/index definitions; `db_apply_schema` creates missing objects.
Its `-additive true` option adds supported missing columns and reconciles
managed full-text fields. The default is `false`.
See [JSON schema files](schema-json.md) for the format, defaults, and transaction
behavior. These procedures load `tjson 1.0.27` or newer on first use.

## Dictionary format and errors

A minimal statement looks like:

```tcl
version 1 kind select table {node table name users} columns {{node col name id}}
```

Optional keys correspond to clauses: `where`, `having`, `joins`, `order_by`,
`group_by`, `limit`, `offset`, `distinct`, `values`, `returning`, and `on_conflict`. Predicate
and expression clauses contain lists of expression dictionaries. `values` maps
column names to expression dictionaries. A join has `table`, `on`, and `type`.
A SELECT can omit `table` when it has an explicit projection. A compound
SELECT uses a `union` dictionary with `left`, `right`, and boolean `all`.
Either form can carry `with`, an ordered list of dictionaries with `name`,
`query`, and optional `columns`, and an optional `recursive` boolean.
`on_conflict` contains a `columns` list and a `values` assignment dictionary.
`db_define_table` returns a separate versioned dictionary with kind `table_def`.

Use builders for normal code; dictionaries can also be inspected and edited with
Tcl's `dict` commands. Compilation validates required fields, unknown or
inapplicable fields, node shapes, supported clauses, types, and a maximum
expression nesting depth of 100. Recompiling an edited value always revalidates
it; no hidden compiled cache can become stale.

Extension errors use an `-errorcode` beginning with `TPERSIST`, followed by a
category such as `VALIDATION`, `TYPE`, `PARAMETER`, `DIALECT`, `UNSUPPORTED`,
`CONNECTION`, or `TRANSACTION`. Tcl argument/type parser errors may retain their
native codes. Database errors retain the driver's error code and SQLSTATE when
provided; some driver errors use `NONE`.

This release has no ORM tracking, relationship loading, migration generation,
connection pool, raw SQL API, window functions, or
table aliases on write statements. RETURNING requires SQLite 3.35+ or PostgreSQL
and is rejected for MySQL. Backend capabilities and type semantics remain those
of the actual database and installed TDBC driver.

## JSONL export/import

`db_tables connection ?-schema name? ?-prefix name?` discovers application tables.
With a prefix it returns matching logical table names, with the prefix removed.
Without a prefix it returns physical names. JSONL backups use physical names.
`db_export_jsonl connection path ?-tables names? ?-schema name? ?-gzip boolean?`
exports schemas and rows. `db_import_jsonl` accepts the same arguments, creates
missing tables from the archived JSON schemas, and restores into empty tables.
Both return row counts and also accept `-deadline` and `-max_bytes`.
See [JSONL backups](jsonl.md) for the format, transaction guarantees and supported
SQLite, PostgreSQL, and MySQL schema features.
