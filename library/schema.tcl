# Copyright Jerily LTD. All Rights Reserved.
# SPDX-FileCopyrightText: 2026 Neofytos Dimitriou (neo@jerily.cy)
# SPDX-License-Identifier: MIT.

# Build, validate, and execute schema DDL.
# Reject fields outside the supported dictionary format.
proc ::tpersist::_fields {dictionary allowed} {
    dict for {key value} $dictionary {
        if {$key ni $allowed} { _fail VALIDATION "unknown dictionary field: $key" }
    }
}

# Read an optional boolean flag.
proc ::tpersist::_flag {dictionary key {default 0}} {
    if {![dict exists $dictionary $key]} { return $default }
    set value [dict get $dictionary $key]
    if {![string is boolean -strict $value]} { _fail VALIDATION "$key requires a boolean" }
    return [expr {!!$value}]
}

# Build and validate a reusable table definition.
proc ::tpersist::db_define_table {name columns args} {
    _defineTable $name $columns 0 {*}$args
}

proc ::tpersist::_defineTable {name columns legacy args} {
    if {[llength $args] % 2} { _fail ARGS "table options must be name/value pairs" }
    set result [dict create version 1 kind table_def name $name columns $columns]
    foreach {key value} $args {
        if {$key ni {-schema -primary_key -unique -foreign_keys -virtual}} { _fail ARGS "unknown table option: $key" }
        dict set result [string range $key 1 end] $value
    }
    _validateTable $result $legacy
    return $result
}

# Validate and quote constraint or index columns.
proc ::tpersist::_columnList {columns available dialect} {
    if {![llength $columns]} { _fail VALIDATION "column list cannot be empty" }
    if {[llength $columns] != [llength [lsort -unique $columns]]} { _fail VALIDATION "duplicate column in constraint or index" }
    set result {}
    foreach column $columns {
        if {$available ne {} && ![dict exists $available $column]} { _fail VALIDATION "unknown constraint column: $column" }
        lappend result [_quote $column $dialect]
    }
    return [join $result {, }]
}

# InnoDB DYNAMIC, 16 KiB pages, utf8mb4. The budget covers the whole key.
proc ::tpersist::_validateKey {names columns {legacy 0}} {
    _columnList $names $columns sqlite
    # Old SQLite and PostgreSQL schemas can predate the MySQL key budget.
    if {$legacy} return
    set bytes 0
    foreach name $names {
        set spec [dict get $columns $name]
        set type [dict get $spec type]
        switch -- $type {
            text { _fail SCHEMA "indexed text column $name requires varchar with an explicit length" }
            binary - blob { _fail SCHEMA "unbounded binary column $name cannot be indexed portably" }
            varchar { incr bytes [expr {4 * [dict get $spec length]}] }
            decimal {
                set precision 10; set scale 0
                if {[dict exists $spec precision]} {set precision [dict get $spec precision]}
                if {[dict exists $spec scale]} {set scale [dict get $spec scale]}
                foreach digits [list [expr {$precision - $scale}] $scale] {
                    incr bytes [expr {4 * ($digits / 9) + [lindex {0 1 1 2 2 3 3 4 4} [expr {$digits % 9}]]}]
                }
            }
            default { incr bytes [dict get {integer 4 bigint 8 boolean 1 real 4 double 8 date 3 timestamp 4} $type] }
        }
    }
    if {$bytes > 3072} { _fail SCHEMA "index on ($names) needs $bytes bytes; the portable limit is 3072" }
}

# SQLite stores the bytes of a text-to-blob cast in the database encoding.
proc ::tpersist::_requireUtf8 {handle table} {
    set needed 0
    dict for {name spec} [dict get $table columns] {
        if {[dict get $spec type] eq "text"} {set needed 1; break}
    }
    if {!$needed} return
    set schema main
    if {[dict exists $table schema]} {set schema [dict get $table schema]}
    set row [lindex [_raw $handle "PRAGMA [_quote $schema sqlite].encoding"] 0]
    if {[dict get $row encoding] ne "UTF-8"} {_fail SCHEMA "portable string columns require a UTF-8 SQLite database"}
}

proc ::tpersist::_stringCheck {name spec dialect} {
    set column [_quote $name $dialect]
    switch -- [list $dialect [dict get $spec type]] {
        {sqlite text} {return "(length(CAST($column AS BLOB)) <= 65535)"}
        {postgresql text} {return "(octet_length(convert_to($column, 'UTF8')) <= 65535)"}
        {sqlite varchar} {
            # SQLite length() stops at U+0000. PostgreSQL rejects it in varchar.
            return "(instr($column, char(0)) = 0 AND length($column) <= [dict get $spec length])"
        }
    }
    return {}
}

# Count Unicode scalar values consistently on Tcl 8.6 and 9.
proc ::tpersist::_validateStringValue {spec value field errorCode} {
    switch -- [dict get $spec type] {
        text {
            if {[string length [encoding convertto utf-8 $value]] > 65535} {
                _fail $errorCode "$field exceeds 65535 UTF-8 bytes"
            }
        }
        varchar {
            set limit [dict get $spec length]
            if {[string first \x00 $value] >= 0} {_fail $errorCode "$field contains NUL in varchar"}
            if {[string length $value] > $limit &&
                [regexp -all {[\x00-\x7f\xc0-\xff]} [encoding convertto utf-8 $value]] > $limit} {
                _fail $errorCode "$field exceeds varchar($limit)"
            }
        }
    }
}

# Check column types, defaults, and table constraints.
proc ::tpersist::_validateTable {definition {legacy 0}} {
    _fields $definition {version kind name schema columns primary_key unique foreign_keys virtual}
    if {[dict get $definition version] ne "1" || [dict get $definition kind] ne "table_def"} {
        _fail VALIDATION "expected a version 1 table definition"
    }
    _quote [dict get $definition name] sqlite
    if {[dict exists $definition schema]} { _quote [dict get $definition schema] sqlite }
    set columns [dict get $definition columns]
    if {![dict size $columns]} { _fail VALIDATION "table requires at least one column" }
    set pk {}
    dict for {name spec} $columns {
        _quote $name sqlite
        _fields $spec {type length precision scale primary_key not_null unique auto_increment default check}
        set type [dict get $spec type]
        if {$type ni {integer bigint real double text varchar blob binary boolean decimal date timestamp}} {
            _fail TYPE "unsupported column type: $type"
        }
        foreach flag {primary_key not_null unique auto_increment} { _flag $spec $flag }
        if {[_flag $spec primary_key]} { lappend pk $name }
        foreach key {length precision scale} {
            if {[dict exists $spec $key]} {
                set value [dict get $spec $key]
                if {![string is integer -strict $value] || $value < 0 || $value > 1000000} {
                    _fail VALIDATION "$key must be an integer between 0 and 1000000"
                }
            }
        }
        if {$type eq "varchar" && (![dict exists $spec length] || [dict get $spec length] < 1)} {
            _fail VALIDATION "varchar requires a positive length"
        }
        if {$type eq "varchar" && [dict get $spec length] > 16383} {
            _fail SCHEMA "varchar length exceeds the utf8mb4 limit of 16383 characters"
        }
        if {[dict exists $spec length] && $type ne "varchar"} { _fail VALIDATION "length is only valid for varchar" }
        if {([dict exists $spec precision] || [dict exists $spec scale]) && $type ne "decimal"} {
            _fail VALIDATION "precision and scale are only valid for decimal"
        }
        if {$type eq "decimal" && [dict exists $spec precision]} {
            if {[dict get $spec precision] < 1 || [dict get $spec precision] > 65} { _fail VALIDATION "decimal precision must be between 1 and 65" }
        }
        if {[dict exists $spec scale] && (![dict exists $spec precision] || [dict get $spec scale] > [dict get $spec precision])} {
            _fail VALIDATION "decimal scale requires precision and must not exceed it"
        }
        if {[dict exists $spec check]} {
            _checkSql [db_expr [dict get $spec check]] $name sqlite
        }
        if {[_flag $spec auto_increment]} {
            if {$type ni {integer bigint} || ![_flag $spec primary_key] || [dict exists $spec default]} {
                _fail VALIDATION "auto_increment requires an integer primary key without a default"
            }
        }
    }
    if {[dict exists $definition primary_key]} {
        if {[llength $pk]} { _fail VALIDATION "specify primary_key on columns or on the table, not both" }
        set pk [dict get $definition primary_key]
        _columnList $pk $columns sqlite
    }
    if {[llength $pk] > 1} {
        foreach name $pk {
            if {[_flag [dict get $columns $name] auto_increment]} { _fail VALIDATION "composite primary keys cannot use auto_increment" }
        }
    }
    if {[llength $pk]} {_validateKey $pk $columns $legacy}
    dict for {name spec} $columns {
        if {[_flag $spec unique]} {_validateKey [list $name] $columns $legacy}
        if {[dict exists $spec default value]} {
            _validateStringValue $spec [dict get $spec default value] "default on $name" SCHEMA
        }
    }
    if {[dict exists $definition unique]} {
        foreach names [dict get $definition unique] {_validateKey $names $columns $legacy}
    }
    if {[dict exists $definition foreign_keys]} {
        foreach fk [dict get $definition foreign_keys] {
            _fields $fk {columns table referenced_columns on_delete on_update}
            _validateKey [dict get $fk columns] $columns $legacy
            _columnList [dict get $fk referenced_columns] {} sqlite
            if {[llength [dict get $fk columns]] != [llength [dict get $fk referenced_columns]]} {
                _fail VALIDATION "foreign key column counts must match"
            }
            _tableName [dict get $fk table] sqlite
            foreach action {on_delete on_update} {
                if {[dict exists $fk $action] && [dict get $fk $action] ni {cascade restrict {no action} {set null} {set default}}} {
                    _fail VALIDATION "unsupported foreign key action"
                }
            }
        }
    }
    _ftsValidate $definition $pk
    return $pk
}

# Normalize a table name or definition into a reference.
proc ::tpersist::_tableParts {table} {
    if {![catch {dict get $table node} node]} {
        _fields $table {node name schema}
        if {$node ne "table"} { _fail VALIDATION "expected a table expression" }
        return $table
    }
    if {![catch {dict get $table kind} kind] && $kind eq "table_def"} {
        set result [dict create node table name [dict get $table name]]
        if {[dict exists $table schema]} { dict set result schema [dict get $table schema] }
        return $result
    }
    return [dict create node table name $table]
}

# Extract the optional prefix while leaving command-specific options for their parser.
proc ::tpersist::_takePrefix {optionsVar} {
    upvar 1 $optionsVar options
    if {[llength $options] % 2} { _fail ARGS "expected option/value pairs" }
    set remaining {}
    set prefix {}
    foreach {key value} $options {
        if {$key eq "-prefix"} {
            set prefix $value
        } else {
            lappend remaining $key $value
        }
    }
    set options $remaining
    return $prefix
}

proc ::tpersist::_prefixedTable {table dialect prefix} {
    set ref [_tableParts $table]
    dict set ref name [_prefixName $dialect $prefix [dict get $ref name]]
    return $ref
}

proc ::tpersist::_prefixedDefinition {definition dialect prefix} {
    if {$prefix eq {}} {return $definition}
    dict set definition name [_prefixName $dialect $prefix [dict get $definition name]]
    if {[dict exists $definition foreign_keys]} {
        dict set definition foreign_keys [lmap fk [dict get $definition foreign_keys] {
            dict set fk table [_prefixedTable [dict get $fk table] $dialect $prefix]
        }]
    }
    return $definition
}

# Quote schema and table names separately.
proc ::tpersist::_tableName {table dialect} {
    set parts [_tableParts $table]
    set sql {}
    if {[dict exists $parts schema]} { append sql [_quote [dict get $parts schema] $dialect] . }
    append sql [_quote [dict get $parts name] $dialect]
    return $sql
}

# DDL defaults cannot use bound parameters. Accept only literal expression
# nodes, with independently validated and escaped SQL representations.
proc ::tpersist::_defaultSql {node dialect} {
    if {[dict get $node node] eq "null"} { _fields $node {node}; return NULL }
    _fields $node {node type value}
    if {[dict get $node node] ne "value"} { _fail VALIDATION "column default requires db_value or db_null" }
    set type [dict get $node type]
    set value [dict get $node value]
    switch -- $type {
        integer - bigint {
            if {![string is entier -strict $value]} { _fail TYPE "invalid integer default" }
            set value [expr {$value + 0}]
            if {$value < -9223372036854775808 || $value > 9223372036854775807} { _fail TYPE "integer default is out of range" }
            return $value
        }
        real - double - decimal {
            if {![regexp {^[+-]?([0-9]+([.][0-9]*)?|[.][0-9]+)([eE][+-]?[0-9]+)?$} $value]} {
                _fail TYPE "invalid numeric default"
            }
            return $value
        }
        boolean {
            if {![string is boolean -strict $value]} { _fail TYPE "invalid boolean default" }
            return [expr {$value ? "TRUE" : "FALSE"}]
        }
        auto - text - date - timestamp {
            if {[string first \x00 $value] >= 0} { _fail VALIDATION "text defaults cannot contain NUL" }
            if {$dialect eq "mysql" && [string first \\ $value] >= 0} {
                return "X'[binary encode hex [encoding convertto utf-8 $value]]'"
            }
            if {$dialect eq "postgresql"} {
                return "E'[string map [list \\ \\\\ ' ''] $value]'"
            }
            return "'[string map [list ' ''] $value]'"
        }
        default { _fail UNSUPPORTED "unsupported default type: $type" }
    }
}

# CHECK expressions use the expression parser for syntax and the DDL literal
# encoder for values. A column check can reference only its own column.
proc ::tpersist::_checkOperand {node column dialect} {
    switch -- [dict get $node node] {
        col {
            if {[dict exists $node table] || [dict get $node name] ne $column} {
                _fail VALIDATION "a column check may reference only $column"
            }
            return [_quote $column $dialect]
        }
        value - null {
            set literal [_defaultSql $node $dialect]
            if {$dialect eq "mysql" && [string match X'* $literal]} {
                return "_utf8mb4 $literal"
            }
            return $literal
        }
        default {_fail VALIDATION "expected a column or literal in check expression"}
    }
}

proc ::tpersist::_checkSql {node column dialect} {
    set kind [dict get $node node]
    switch -- $kind {
        eq - ne - lt - le - gt - ge {
            set op [dict get {eq = ne <> lt < le <= gt > ge >=} $kind]
            set left [_checkOperand [dict get $node left] $column $dialect]
            set right [_checkOperand [dict get $node right] $column $dialect]
            return "($left $op $right)"
        }
        and - or {
            set terms [lmap term [dict get $node items] {_checkSql $term $column $dialect}]
            return "([join $terms " [string toupper $kind] "])"
        }
        not {return "(NOT [_checkSql [dict get $node expr] $column $dialect])"}
        is_null - is_not_null {
            set op [expr {$kind eq "is_null" ? "IS NULL" : "IS NOT NULL"}]
            return "([_checkOperand [dict get $node expr] $column $dialect] $op)"
        }
        in - not_in {
            set op [expr {$kind eq "in" ? "IN" : "NOT IN"}]
            set left [_checkOperand [dict get $node expr] $column $dialect]
            set items [lmap term [dict get $node items] {_checkOperand $term $column $dialect}]
            if {![llength $items]} {_fail VALIDATION "a check membership list must not be empty"}
            return "($left $op ([join $items {, }]))"
        }
        default {_fail VALIDATION "unsupported predicate in column check"}
    }
}

# Compile a validated column for CREATE TABLE or ADD COLUMN.
proc ::tpersist::_columnSql {name spec dialect} {
    set type [dict get $spec type]
    switch -- $type {
        binary - blob { set sqlType [expr {$dialect eq "postgresql" ? "BYTEA" : "BLOB"}] }
        real { set sqlType [expr {$dialect eq "mysql" ? "FLOAT" : "REAL"}] }
        double { set sqlType [expr {$dialect eq "mysql" ? "DOUBLE" : "DOUBLE PRECISION"}] }
        varchar { set sqlType "VARCHAR([dict get $spec length])" }
        decimal {
            set sqlType DECIMAL
            if {[dict exists $spec precision]} {
                append sqlType ([dict get $spec precision]
                if {[dict exists $spec scale]} { append sqlType ,[dict get $spec scale] }
                append sqlType )
            }
        }
        default { set sqlType [string toupper $type] }
    }
    set sql "[_quote $name $dialect] $sqlType"
    if {[_flag $spec auto_increment]} {
        switch -- $dialect {
            sqlite {
                if {$type ne "integer"} { _fail UNSUPPORTED "SQLite auto_increment requires type integer" }
                append sql { PRIMARY KEY AUTOINCREMENT}
            }
            postgresql { append sql { GENERATED BY DEFAULT AS IDENTITY} }
            mysql { append sql { AUTO_INCREMENT} }
        }
    }
    if {[_flag $spec not_null]} { append sql { NOT NULL} }
    if {[_flag $spec unique] && $dialect ne "mysql"} { append sql { UNIQUE} }
    if {[dict exists $spec default]} {
        set value [_defaultSql [dict get $spec default] $dialect]
        if {$dialect eq "mysql" && $type eq "text" && $value ne "NULL"} {set value "($value)"}
        append sql " DEFAULT $value"
    }
    set limit [_stringCheck $name $spec $dialect]
    if {$limit ne {}} {append sql " CHECK $limit"}
    if {[dict exists $spec check]} {
        if {$dialect eq "mysql" && [_flag $spec auto_increment]} {
            _fail UNSUPPORTED "MySQL does not allow a check on an auto-increment column"
        }
        append sql " CHECK [_checkSql [db_expr [dict get $spec check]] $name $dialect]"
    }
    return $sql
}

# Compile a table definition for the selected dialect.
proc ::tpersist::_createTableSql {definition dialect ifNotExists {legacy 0}} {
    set pk [_validateTable $definition $legacy]
    if {$dialect eq "sqlite" && [dict exists $definition virtual]} {
        dict for {field search} [dict get $definition virtual] {
            set id [dict get $search document_id]
            set spec [dict get $definition columns $id]
            if {[dict get $spec type] eq "bigint" && ![_flag $spec not_null]} {
                _fail VALIDATION "SQLite bigint document_id $id requires not_null"
            }
        }
    }
    set pieces {}
    dict for {name spec} [dict get $definition columns] {
        lappend pieces [_columnSql $name $spec $dialect]
    }
    if {[llength $pk]} {
        set inline [expr {$dialect eq "sqlite" && [llength $pk] == 1 && [_flag [dict get $definition columns [lindex $pk 0]] auto_increment]}]
        if {!$inline} { lappend pieces "PRIMARY KEY ([_columnList $pk [dict get $definition columns] $dialect])" }
    }
    set unique {}
    if {$dialect eq "mysql"} {
        dict for {name spec} [dict get $definition columns] {
            if {[_flag $spec unique]} {lappend unique [list $name]}
        }
    }
    if {[dict exists $definition unique]} {lappend unique {*}[dict get $definition unique]}
    set number 0
    foreach names $unique {
        set key UNIQUE
        if {$dialect eq "mysql"} {append key " KEY __tpersist_u_[incr number]"}
        lappend pieces "$key ([_columnList $names [dict get $definition columns] $dialect])"
    }
    if {[dict exists $definition foreign_keys]} {
        set number 0
        foreach fk [dict get $definition foreign_keys] {
            set key "FOREIGN KEY"
            if {$dialect eq "mysql"} {append key " __tpersist_fk_[incr number]"}
            set sql "$key ([_columnList [dict get $fk columns] {} $dialect]) REFERENCES [_tableName [dict get $fk table] $dialect] ([_columnList [dict get $fk referenced_columns] {} $dialect])"
            foreach action {on_delete on_update} {
                if {[dict exists $fk $action]} {
                    set value [dict get $fk $action]
                    if {$dialect eq "mysql" && $value eq "set default"} { _fail UNSUPPORTED "MySQL does not support SET DEFAULT foreign key actions" }
                    append sql " [string toupper [string map {_ { }} $action]] [string toupper $value]"
                }
            }
            lappend pieces $sql
        }
    }
    set sql {CREATE TABLE }
    if {$ifNotExists} { append sql {IF NOT EXISTS } }
    append sql [_tableName $definition $dialect] " (" [join $pieces {, }] ")"
    if {$dialect eq "mysql"} {
        append sql { ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 ROW_FORMAT=DYNAMIC}
    }
    return $sql
}

# Return CREATE TABLE SQL without executing it.
proc ::tpersist::db_schema_sql {definition args} {
    set prefix [_takePrefix args]
    if {[llength $args] ni {0 2} || ([llength $args] && [lindex $args 0] ne "-dialect")} {
        _fail ARGS "expected: db_schema_sql definition ?-dialect sqlite|postgresql|mysql? ?-prefix name?"
    }
    set dialect [expr {[llength $args] ? [_dialect [lindex $args 1]] : "sqlite"}]
    return [_createTableSql [_prefixedDefinition $definition $dialect $prefix] $dialect 0]
}

# Execute DDL while respecting transaction restrictions.
proc ::tpersist::_ddl {handle sql} {
    set c [_connection $handle]
    if {[dict get $c dialect] eq "mysql" && [dict get $c transaction]} {
        _fail TRANSACTION "MySQL schema commands require no active transaction because DDL can commit implicitly"
    }
    _raw $handle $sql
    return
}

# Read the supported boolean DDL option.
proc ::tpersist::_ddlOption {args name} {
    if {![llength $args]} { return 0 }
    if {[llength $args] != 2 || [lindex $args 0] ne $name || ![string is boolean -strict [lindex $args 1]]} {
        _fail ARGS "expected $name boolean"
    }
    return [expr {!![lindex $args 1]}]
}

# Create a table from its definition.
proc ::tpersist::db_create_table {handle definition args} {
    set prefix [_takePrefix args]
    set flag [_ddlOption $args -if_not_exists]
    set dialect [db_dialect $handle]
    set definition [_prefixedDefinition $definition $dialect $prefix]
    set sql [_createTableSql $definition $dialect $flag [_flag [_connection $handle] legacy_keys]]
    if {$dialect eq "sqlite"} {_requireUtf8 $handle $definition}
    if {[dict exists $definition virtual] && [dict size [dict get $definition virtual]]} {
        set plan [_ftsPlan $handle $definition 0]
        _ftsTransaction $handle {
            _ddl $handle $sql
            _ftsExecute $handle $definition $plan
        }
    } else {
        _ddl $handle $sql
    }
    return
}

# Drop the named table.
proc ::tpersist::db_drop_table {handle table args} {
    set prefix [_takePrefix args]
    set flag [_ddlOption $args -if_exists]
    set dialect [dict get [_connection $handle] dialect]
    if {$dialect eq "mysql" && [dict get [_connection $handle] transaction]} {
        _fail TRANSACTION "MySQL schema commands require no active transaction because DDL can commit implicitly"
    }
    set sql {DROP TABLE }
    if {$flag} { append sql {IF EXISTS } }
    set table [_prefixedTable $table $dialect $prefix]
    if {[string match -nocase __tpfts_* [dict get $table name]]} {_fail VALIDATION "cannot drop a reserved full-text object directly"}
    append sql [_tableName $table $dialect]
    if {$dialect eq "mysql"} {
        # The column and index belong to the base table. If a foreign key
        # rejects its DROP, both must stay intact despite implicit DDL commits.
        _ddl $handle $sql
        if {[_ftsHasCatalog $handle $table]} {
            _raw $handle "DELETE FROM [_ftsCatalog $handle $table] WHERE base_name=:base" [dict create base [dict get $table name]]
        }
        return
    }
    set plan [_ftsPlan $handle $table 1]
    if {[llength $plan]} {
        _ftsTransaction $handle {
            _ftsExecute $handle $table $plan
            _ddl $handle $sql
        }
    } else {
        _ddl $handle $sql
    }
    return
}

# Create an index with validated columns and options.
proc ::tpersist::db_create_index {handle name table columns args} {
    set dialect [dict get [_connection $handle] dialect]
    set prefix [_takePrefix args]
    set name [_prefixName $dialect $prefix $name]
    set table [_prefixedTable $table $dialect $prefix]
    set sql [_createIndexSql $name $table $columns $dialect {*}$args]
    set metadata [_schemaTableColumns $handle $table $dialect 1]
    set specs {}
    set keys {}
    foreach column $columns {
        set key [_schemaColumnKey $column $dialect]
        if {![dict exists $metadata types $key]} {_fail SCHEMA "unknown index column: $column"}
        dict set specs $key [_nativeKeySpec [dict get $metadata types $key] $dialect]
        lappend keys $key
    }
    _validateKey $keys $specs [_flag [_connection $handle] legacy_keys]
    _ddl $handle $sql
}

# Compile index SQL for execution or preflight validation.
proc ::tpersist::_createIndexSql {name table columns dialect args} {
    if {[string match -nocase __tpfts_* $name]} {_fail VALIDATION "reserved full-text index name: $name"}
    if {[regexp -nocase {^__tpersist_(fk|u)_[0-9]+$} $name]} {_fail VALIDATION "reserved constraint index name: $name"}
    if {[llength $args] % 2} { _fail ARGS "index options must be name/value pairs" }
    set flags {unique 0 if_not_exists 0 descending {}}
    foreach {key value} $args {
        if {$key ni {-unique -if_not_exists -descending}} { _fail ARGS "unknown index option: $key" }
        dict set flags [string range $key 1 end] $value
    }
    set unique [_flag $flags unique]
    set exists [_flag $flags if_not_exists]
    # Quote identifiers separately from directions; never accept SQL fragments.
    _columnList $columns {} $dialect
    set descending [dict get $flags descending]
    if {[llength $descending]} { _columnList $descending {} $dialect }
    foreach column $descending {
        if {$column ni $columns} { _fail VALIDATION "descending column is not in the index: $column" }
    }
    set indexed {}
    foreach column $columns {
        set part [_quote $column $dialect]
        if {$column in $descending} { append part { DESC} }
        lappend indexed $part
    }
    if {$exists && $dialect eq "mysql"} { _fail UNSUPPORTED "MySQL CREATE INDEX does not support IF NOT EXISTS" }
    set indexName [_quote $name $dialect]
    set parts [_tableParts $table]
    if {$dialect eq "sqlite" && [dict exists $parts schema]} {
        set indexName "[_quote [dict get $parts schema] $dialect].$indexName"
        dict unset parts schema
    }
    set sql {CREATE }
    if {$unique} { append sql {UNIQUE } }
    append sql {INDEX }
    if {$exists} { append sql {IF NOT EXISTS } }
    append sql "$indexName ON [_tableName $parts $dialect] ([join $indexed {, }])"
    return $sql
}

namespace eval ::tpersist { namespace export db_* }
