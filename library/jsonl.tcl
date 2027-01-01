# Copyright Jerily LTD. All Rights Reserved.
# SPDX-License-Identifier: MIT.

proc ::tpersist::_jsonlOptions {path args} {
    if {[llength $args] % 2} {_fail ARGS "JSONL options must be name/value pairs"}
    set options [dict create schema {} gzip [string match *.gz $path] deadline {} max_bytes {}]
    foreach {key value} $args {
        switch -- $key {
            -tables {dict set options tables $value}
            -schema {dict set options schema $value}
            -gzip {
                if {![string is boolean -strict $value]} {_fail ARGS "-gzip requires a boolean"}
                dict set options gzip [expr {!!$value}]
            }
            -deadline - -max_bytes {
                if {![string is entier -strict $value] || $value < 0} {_fail ARGS "$key requires a nonnegative integer"}
                dict set options [string range $key 1 end] $value
            }
            default {_fail ARGS "unknown JSONL option: $key"}
        }
    }
    return $options
}

proc ::tpersist::_jsonlCheck {options {path {}}} {
    if {[dict get $options deadline] ne {} && [clock milliseconds] >= [dict get $options deadline]} {_fail LIMIT "JSONL operation deadline exceeded"}
    if {$path ne {} && [dict get $options max_bytes] ne {} && [file size $path] > [dict get $options max_bytes]} {_fail LIMIT "JSONL file size limit exceeded"}
}

proc ::tpersist::_jsonlWrite {channel record} {
    ::tjson::jsonl_puts $channel [list M $record]
}

# Tcl's gunzip channel can report EOF for a truncated trailer. Verify the
# inflater reached its own end marker before using the archive. Read bounded
# chunks and discard output; this pass never buffers the whole backup.
proc ::tpersist::_jsonlValidateGzip {channel options} {
    set stream [zlib stream gunzip]
    try {
        while {![eof $channel]} {
            _jsonlCheck $options
            set chunk [read $channel 4096]
            if {$chunk eq {}} break
            $stream put $chunk
            while {[$stream get 65536] ne {}} {}
        }
        if {![$stream eof]} {_fail JSON "incomplete gzip stream"}
    } finally {$stream close}
    seek $channel 0
}

proc ::tpersist::_jsonlReady {handle} {
    package require tjson 1.0.30
    if {[dict get [_connection $handle] transaction]} {_fail TRANSACTION "JSONL export/import requires no active transaction"}
}

# TIMESTAMP values must travel in the same time zone on both ends. Preserve a
# literal zero in AUTO_INCREMENT columns and restore the caller's session.
proc ::tpersist::_mysqlArchiveSession {handle} {
    foreach row [_raw $handle {SHOW SESSION VARIABLES WHERE Variable_name IN ('time_zone','sql_mode','foreign_key_checks','unique_checks')}] {
        dict set vars [dict get $row Variable_name] [dict get $row Value]
    }
    set saved [dict create zone [dict get $vars time_zone] mode [dict get $vars sql_mode] \
        fk [expr {[dict get $vars foreign_key_checks] eq "ON"}] uk [expr {[dict get $vars unique_checks] eq "ON"}]]
    set modes [split [dict get $saved mode] ,]
    if {"NO_AUTO_VALUE_ON_ZERO" ni $modes} {lappend modes NO_AUTO_VALUE_ON_ZERO}
    _raw $handle {SET SESSION time_zone='+00:00', SESSION sql_mode=:mode, SESSION foreign_key_checks=1, SESSION unique_checks=1} [dict create mode [join $modes ,]]
    return $saved
}

proc ::tpersist::_mysqlRestoreSession {handle saved} {
    _raw $handle {SET SESSION time_zone=:zone, SESSION sql_mode=:mode,
        SESSION foreign_key_checks=CAST(:fk AS UNSIGNED), SESSION unique_checks=CAST(:uk AS UNSIGNED)} $saved
}

# Export an atomic file from one consistent snapshot. Failed exports never
# replace a previous backup. PostgreSQL cursors avoid buffering entire tables.
proc ::tpersist::db_export_jsonl {handle path args} {
    _jsonlReady $handle
    set legacy [_flag [_connection $handle] legacy_keys]
    set options [_jsonlOptions $path {*}$args]
    set schema [_backupSchema $handle [dict get $options schema]]
    set dialect [db_dialect $handle]
    set channel {}; set temporary {}
    try {
        _jsonlCheck $options
        if {$dialect eq "mysql"} {
            set saved [_mysqlArchiveSession $handle]
            _raw $handle {SET TRANSACTION ISOLATION LEVEL REPEATABLE READ}
        }
        db_begin $handle
        if {$dialect eq "postgresql"} {_raw $handle {SET TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY}}
        set tables [db_tables $handle -schema $schema]
        if {[dict exists $options tables]} {set tables [_backupNames $tables [dict get $options tables]]}
        set snapshots {}; set byName {}
        foreach name $tables {
            _jsonlCheck $options
            if {$dialect eq "mysql"} {
                # Hold a metadata lock through the final row of the snapshot.
                _raw $handle "SELECT 1 FROM [_tableName [db_table $name -schema $schema] mysql] LIMIT 0"
            }
            set snapshot [_backupTable $handle $schema $name]
            dict set byName $name $snapshot
            lappend snapshots $snapshot
        }
        set schemaJson [::tjson::typed_to_json [list M [dict create version {N 1} tables [list L $snapshots]]]]
        set definitions [_backupOrder [dict get [_schemaDocument $schemaJson $legacy] tables]]
        set snapshots [lmap definition $definitions {dict get $byName [dict get $definition name]}]
        set channel [file tempfile temporary [file join [file dirname $path] .tpersist-jsonl-]]
        if {[dict get $options gzip]} {zlib push gzip $channel}
        fconfigure $channel -translation binary
        _jsonlWrite $channel [dict create format {S tpersist} version {N 1} dialect [list S $dialect] created_at [list N [clock seconds]] schema [list M [dict create version {N 1} tables [list L $snapshots]]]]
        set counts {}
        foreach definition $definitions {
            set name [dict get $definition name]
            set columns [dict get $definition columns]
            set table [db_table $name -schema $schema]
            dict set counts $name 0
            if {$dialect eq "postgresql"} {
                set sql "SELECT [_columnList [dict keys $columns] $columns $dialect] FROM [_tableName $table $dialect]"
                _raw $handle "DECLARE tpersist_jsonl NO SCROLL CURSOR FOR $sql"
                try {
                    while {1} {
                        _jsonlCheck $options $temporary
                        set rows [_raw $handle {FETCH FORWARD 256 FROM tpersist_jsonl}]
                        if {![llength $rows]} break
                        foreach row $rows {
                            _jsonlRow $channel $name $columns $row
                            dict incr counts $name
                        }
                        flush $channel
                    }
                } finally {_raw $handle {CLOSE tpersist_jsonl}}
            } else {
                db_foreach_row $handle row [db_select $table -columns [dict keys $columns]] {
                    _jsonlRow $channel $name $columns $row
                    dict incr counts $name
                    if {[dict get $counts $name] % 256 == 0} {flush $channel; _jsonlCheck $options $temporary}
                }
            }
        }
        set typedCounts {}
        dict for {name count} $counts {dict set typedCounts $name [list N $count]}
        _jsonlWrite $channel [dict create complete {BOOL 1} counts [list M $typedCounts]]
        close $channel
        set channel {}
        _jsonlCheck $options $temporary
        db_commit $handle
        file rename -force $temporary $path
        set temporary {}
        return $counts
    } on error {message opts} {
        catch {db_rollback $handle}
        return -options $opts $message
    } finally {
        if {$channel ne {}} {catch {close $channel}}
        if {$temporary ne {}} {file delete -force $temporary}
        if {[info exists saved]} {_mysqlRestoreSession $handle $saved}
    }
}

proc ::tpersist::_jsonlScalar {spec value field} {
    if {[dict get $spec type] eq "boolean"} {
        if {![string is boolean -strict $value]} {_fail JSON "invalid boolean in $field"}
        return [expr {$value ? 1 : 0}]
    }
    _validateStringValue $spec $value $field LIMIT
    return $value
}

# Numbers are strings to preserve all 64-bit integers and decimal digits through
# JSON readers. NULL is explicit; binary columns are base64, including empty blobs.
proc ::tpersist::_jsonlRow {channel table columns row} {
    set values {}
    dict for {name spec} $columns {
        if {![dict exists $row $name]} {dict set values $name {N null}; continue}
        set value [_jsonlScalar $spec [dict get $row $name] $table.$name]
        if {[dict get $spec type] in {binary blob}} {set value [binary encode base64 -maxlen 0 $value]}
        if {[dict get $spec type] ni {binary blob} && [string first \x00 $value] >= 0} {
            dict set values $name [list M [dict create utf8 [list S [binary encode base64 -maxlen 0 [encoding convertto utf-8 $value]]]]]
        } else {dict set values $name [list S $value]}
    }
    _jsonlWrite $channel [dict create table [list S $table] values [list M $values]]
}

proc ::tpersist::_jsonlHeader {root {legacy 0}} {
    set fields [_schemaFields $root {format version dialect created_at schema} {format version dialect schema} backup]
    if {[_schemaNode [dict get $fields format] string backup.format] ne "tpersist" ||
        [_schemaNode [dict get $fields version] number backup.version] ne "1"} {_fail JSON "unsupported JSONL backup format"}
    set schema [_schemaFromNode [dict get $fields schema] $legacy]
    # Archives name tables within a schema, never destination schemas or SQL.
    foreach definition [dict get $schema tables] {
        if {[dict exists $definition schema]} {_fail JSON "backup tables must be unqualified"}
        if {[dict exists $definition foreign_keys]} {
            foreach fk [dict get $definition foreign_keys] {
                if {[dict exists [_tableParts [dict get $fk table]] schema]} {_fail JSON "backup foreign keys must be unqualified"}
            }
        }
    }
    return $schema
}

# Create missing tables from the archived schema, then import into empty tables
# in a single transaction. SQLite and PostgreSQL roll back DDL as well as rows.
proc ::tpersist::db_import_jsonl {handle path args} {
    _jsonlReady $handle
    set legacy [_flag [_connection $handle] legacy_keys]
    set options [_jsonlOptions $path {*}$args]
    set schema [_backupSchema $handle [dict get $options schema]]
    set dialect [db_dialect $handle]
    set channel {}; set statements {}
    set createdTables {}; set createdIndexes {}
    try {
        _jsonlCheck $options $path
        set channel [open $path rb]
        if {[dict get $options gzip]} {
            _jsonlValidateGzip $channel $options
            zlib push gunzip $channel
        }
        fconfigure $channel -translation binary
        if {![::tjson::jsonl_gets -handle $channel root]} {_fail JSON "empty JSONL backup"}
        try {set document [_jsonlHeader $root $legacy]} finally {::tjson::destroy $root}
        set definitions [_backupOrder [dict get $document tables]]
        set allNames [lmap definition $definitions {dict get $definition name}]
        set selected $allNames
        if {[dict exists $options tables]} {set selected [_backupNames $allNames [dict get $options tables]]}
        if {$dialect eq "mysql"} {
            set saved [_mysqlArchiveSession $handle]
            set lockName [dict get [lindex [_raw $handle {SELECT SHA2(CONCAT('tpersist-import:',:schema),256) AS name} [dict create schema $schema]] 0] name]
            if {![dict get [lindex [_raw $handle {SELECT GET_LOCK(:name,0) AS ok} [dict create name $lockName]] 0] ok]} {
                _fail TRANSACTION "another MySQL restore is active for $schema"
            }
            set locked 1
            set hadCatalog [_ftsHasCatalog $handle [db_table __tpfts_catalog -schema $schema]]
        } else {db_begin $handle}
        set available [db_tables $handle -schema $schema]
        set existingIndexes {}
        set indexesByTable {}
        foreach index [dict get $document indexes] {dict lappend indexesByTable [dict get $index table name] $index}
        set byName {}; set counts {}; set imported {}; set targets {}
        foreach definition $definitions {
            set name [dict get $definition name]
            if {$dialect eq "sqlite" && [string match -nocase sqlite_* $name]} {_fail JSON "system tables cannot be imported"}
            dict set byName $name $definition
            dict set counts $name 0
            if {$name ni $selected} continue
            dict set imported $name 0
            set target $definition
            dict set target schema $schema
            if {[dict exists $target foreign_keys]} {
                set fks {}
                foreach fk [dict get $target foreign_keys] {
                    # SQLite REFERENCES always resolves within the table's schema.
                    if {$dialect ne "sqlite"} {dict set fk table [db_table [dict get [_tableParts [dict get $fk table]] name] -schema $schema]}
                    lappend fks $fk
                }
                dict set target foreign_keys $fks
            }
            dict set targets $name $target
            if {$name ni $available} {
                db_create_table $handle [dict remove $target virtual]
                if {$dialect eq "mysql"} {lappend createdTables $target}
            } else {
                if {$dialect eq "postgresql"} {_raw $handle "LOCK TABLE [_tableName $target $dialect] IN ACCESS EXCLUSIVE MODE"}
                set live [_backupTable $handle $schema $name]
                set liveDoc [_schemaDocument [::tjson::typed_to_json [list M [dict create version {N 1} tables [list L [list $live]]]]] $legacy]
                set liveTable [lindex [dict get $liveDoc tables] 0]
                if {[_createTableSql $liveTable $dialect 0 $legacy] ne [_createTableSql $definition $dialect 0 $legacy]} {_fail SCHEMA "existing table does not match archived schema: $name"}
                if {[dict exists $liveTable virtual]} {
                    dict for {field spec} [dict get $liveTable virtual] {
                        if {![dict exists $definition virtual $field] || $spec ne [dict get $definition virtual $field]} {
                            _fail SCHEMA "existing full-text field does not match archived schema: $name.$field"
                        }
                    }
                }
                if {$dialect eq "mysql" && [dict exists $definition virtual] &&
                    (![dict exists $liveTable virtual] || [dict get $definition virtual] ne [dict get $liveTable virtual])} {
                    _fail SCHEMA "existing MySQL full-text fields must match the archive: $name"
                }
                foreach index [dict get $liveDoc indexes] {
                    if {$index ni [dict get $document indexes]} {_fail SCHEMA "existing index does not match archived schema: [dict get $index name]"}
                    lappend existingIndexes [dict get $index name]
                }
            }
            if {[llength [_raw $handle "SELECT 1 FROM [_tableName $target $dialect] LIMIT 1"]]} {_fail VALIDATION "import requires empty tables: $name"}
            # A later foreign key can reference a named unique index on this table.
            if {[dict exists $indexesByTable $name]} {
                foreach index [dict get $indexesByTable $name] {
                    set ix [dict get $index name]
                    if {$ix in $existingIndexes} continue
                    db_create_index $handle $ix $target [dict get $index columns] -unique [dict get $index unique] -descending [dict get $index descending]
                    if {$dialect eq "mysql" && $name in $available} {lappend createdIndexes [list $target $ix]}
                }
            }
            if {$dialect eq "mysql" && $name ni $available && [dict exists $target virtual]} {_ftsApply $handle $target 0}
            set names {}; set binds {}; set i 0
            dict for {column spec} [dict get $definition columns] {
                lappend names [_quote $column $dialect]
                lappend binds :p[incr i]
            }
            set db [dict get [_connection $handle] command]
            set statement [$db prepare "INSERT INTO [_tableName $target $dialect] ([join $names ,]) VALUES ([join $binds ,])"]
            dict set statements $name $statement
            set i 0
            dict for {column spec} [dict get $definition columns] {
                incr i
                if {[dict get $spec type] in {binary blob}} {$statement paramtype p$i varbinary}
            }
        }
        if {$dialect eq "mysql"} {
            # Finish all implicitly committing DDL before the data transaction.
            _raw $handle {SET TRANSACTION ISOLATION LEVEL REPEATABLE READ}
            db_begin $handle
            dict for {name target} $targets {
                if {[llength [_raw $handle "SELECT 1 FROM [_tableName $target mysql] LIMIT 1 FOR UPDATE"]]} {
                    _fail VALIDATION "import requires empty tables: $name"
                }
            }
        }
        set complete 0
        while {[::tjson::jsonl_gets -handle $channel root]} {
            try {
                _jsonlCheck $options
                if {$complete} {_fail JSON "records after JSONL footer"}
                set fields [_schemaNode $root object record]
                if {[dict exists $fields complete]} {
                    _schemaFields $root {complete counts} {complete counts} footer
                    if {![_schemaNode [dict get $fields complete] boolean footer.complete]} {_fail JSON "incomplete JSONL backup"}
                    set actual [_schemaNode [dict get $fields counts] object footer.counts]
                    if {[lsort [dict keys $actual]] ne [lsort $allNames]} {_fail JSON "invalid JSONL footer tables"}
                    dict for {name node} $actual {
                        if {[_schemaNode $node number footer.count] ne [dict get $counts $name]} {_fail JSON "JSONL row count mismatch: $name"}
                    }
                    set complete 1
                    continue
                }
                _schemaFields $root {table values} {table values} row
                set name [_schemaNode [dict get $fields table] string row.table]
                if {![dict exists $byName $name]} {_fail JSON "unknown JSONL table: $name"}
                set columns [dict get $byName $name columns]
                set values [_schemaNode [dict get $fields values] object row.values]
                if {[lsort [dict keys $values]] ne [lsort [dict keys $columns]]} {_fail JSON "JSONL columns do not match archived schema: $name"}
                set params {}; set i 0
                dict for {column spec} $columns {
                    incr i
                    set node [dict get $values $column]
                    if {[::tjson::is_null $node]} continue
                    if {[::tjson::is_object $node] && [dict get $spec type] ni {binary blob}} {
                        set encoded [_schemaFields $node {utf8} {utf8} row.value]
                        set value [_schemaNode [dict get $encoded utf8] string row.value.utf8]
                        set value [encoding convertfrom utf-8 [binary decode base64 -strict $value]]
                    } else {set value [_schemaNode $node string row.value]}
                    if {[dict get $spec type] in {binary blob}} {
                        set decoded [binary decode base64 -strict $value]
                        if {[binary encode base64 -maxlen 0 $decoded] ne $value} {_fail JSON "noncanonical base64 in JSONL row"}
                        set value $decoded
                    }
                    if {$dialect eq "postgresql" && $name in $selected && [dict get $spec type] ni {binary blob} &&
                        [string first \x00 $value] >= 0} {_fail UNSUPPORTED "PostgreSQL cannot store NUL in $name.$column"}
                    if {$dialect eq "mysql" && $name in $selected && [dict get $spec type] eq "timestamp" &&
                        [regexp {\.[0-9]*[1-9]} $value]} {_fail LIMIT "MySQL timestamp in $name.$column requires whole seconds"}
                    dict set params p$i [_jsonlScalar $spec $value $name.$column]
                }
                if {$name in $selected} {
                    set rs [[dict get $statements $name] execute $params]
                    $rs close
                    dict incr imported $name
                }
                dict incr counts $name
            } finally {::tjson::destroy $root}
        }
        if {!$complete} {_fail JSON "missing JSONL completion footer"}
        # Closing the gzip reader must succeed before committing anything.
        close $channel
        set channel {}
        foreach statement [dict values $statements] {$statement close}
        set statements {}
        if {$dialect ne "mysql"} {
            dict for {name target} $targets {
                if {[dict exists $target virtual]} {_ftsApply $handle $target 0}
            }
        }
        if {$dialect eq "postgresql"} {
            dict for {name target} $targets {
                dict for {column spec} [dict get $target columns] {
                    if {![_flag $spec auto_increment]} continue
                    # Transactional ALTER SEQUENCE avoids setval's non-rollback
                    # side effects on a pre-existing empty destination table.
                    set relation [_tableName $target $dialect]
                    set sequence [dict get [lindex [_raw $handle {SELECT pg_get_serial_sequence(:relation, :column) AS name} [dict create relation $relation column $column]] 0] name]
                    set next [dict get [lindex [_raw $handle "SELECT COALESCE(MAX([_quote $column $dialect]),0) + 1 AS n FROM $relation"] 0] n]
                    if {![string is entier -strict $next] || $next < 1} {_fail JSON "invalid identity sequence value"}
                    # pg_get_serial_sequence returns a server-quoted qualified name.
                    _raw $handle "ALTER SEQUENCE $sequence RESTART WITH $next"
                }
            }
        }
        _jsonlCheck $options
        # A lost COMMIT response has an unknown outcome. Never issue destructive
        # cleanup after this point, even if a driver reports a connection error.
        set committing 1
        db_commit $handle
        return $imported
    } on error {message opts} {
        catch {db_rollback $handle}
        if {$dialect eq "mysql" && [info exists locked] && ![info exists committing]} {
            foreach target [lreverse $createdTables] {db_drop_table $handle $target}
            foreach item [lreverse $createdIndexes] {
                lassign $item target ix
                _ddl $handle "DROP INDEX [_quote $ix mysql] ON [_tableName $target mysql]"
            }
            set cat [db_table __tpfts_catalog -schema $schema]
            if {[info exists hadCatalog] && !$hadCatalog && [_ftsHasCatalog $handle $cat] &&
                ![llength [_raw $handle "SELECT 1 FROM [_tableName $cat mysql] LIMIT 1"]]} {
                _ddl $handle "DROP TABLE [_tableName $cat mysql]"
            }
        }
        return -options $opts $message
    } finally {
        if {[info exists locked]} {_raw $handle {SELECT RELEASE_LOCK(:name)} [dict create name $lockName]}
        if {[info exists saved]} {_mysqlRestoreSession $handle $saved}
        foreach statement [dict values $statements] {catch {$statement close}}
        if {$channel ne {}} {catch {close $channel}}
    }
}
