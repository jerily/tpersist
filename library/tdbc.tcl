# Copyright Jerily LTD. All Rights Reserved.
# SPDX-FileCopyrightText: 2026 Neofytos Dimitriou (neo@jerily.cy)
# SPDX-License-Identifier: MIT.

# Manage TDBC connections, execution, and transactions.
namespace eval ::tpersist {
    variable connections {}
    variable serial 0
}

# Raise a categorized tpersist error.
proc ::tpersist::_fail {code message} {
    return -code error -errorcode [list TPERSIST $code] $message
}

# Look up an open connection handle.
proc ::tpersist::_connection {handle} {
    variable connections
    if {![dict exists $connections $handle]} {
        _fail CONNECTION "unknown or closed connection handle"
    }
    return [dict get $connections $handle]
}

# Validate the requested database dialect.
proc ::tpersist::_dialect {dialect} {
    if {$dialect eq "postgres"} {return postgresql}
    if {$dialect ni {sqlite postgresql mysql}} {
        _fail DIALECT "dialect must be sqlite, postgresql, or mysql"
    }
    return $dialect
}

# Escape an SQL identifier for the selected dialect.
proc ::tpersist::_quote {name dialect} {
    if {$name eq {} || [string first \x00 $name] >= 0} {
        _fail VALIDATION "identifiers must be nonempty and contain no NUL characters"
    }
    set q [expr {$dialect eq "mysql" ? "`" : "\""}]
    return $q[string map [list $q $q$q] $name]$q
}

# Load the adapter before calling its public connection interface.
proc ::tpersist::_adapter {dialect} {
    if {[catch {package require tpersist-$dialect 0.1.8} message]} {
        return -code error -errorcode [list TPERSIST DRIVER $dialect] "cannot load tpersist-$dialect: $message"
    }
    return ::tpersist_$dialect
}

# Open an autocommit connection using the host's configuration dictionary.
proc ::tpersist::db_connect_config {config} {
    set dialect [_dialect [dict get $config db_dialect]]
    set adapter [_adapter $dialect]
    set options [${adapter}::connection_options $config]
    return [_connect $dialect $adapter $options 0]
}

# Open and register a TDBC connection.
proc ::tpersist::db_connect {args} {
    if {[llength $args] % 2} { _fail ARGS "connection options must be name/value pairs" }
    set dialect sqlite
    set autobegin 1
    set legacy 0
    set database {}
    set options {}
    foreach {key val} $args {
        switch -- $key {
            -dialect { set dialect [_dialect $val] }
            -database { set database $val }
            -legacy_keys {
                if {![string is boolean -strict $val]} {_fail ARGS "-legacy_keys requires a boolean"}
                set legacy [expr {!!$val}]
            }
            -autobegin {
                if {![string is boolean -strict $val]} { _fail ARGS "-autobegin requires a boolean" }
                set autobegin [expr {!!$val}]
            }
            default { lappend options $key $val }
        }
    }
    if {$database ne {}} {lappend options -database $database}
    if {$legacy && $dialect eq "mysql"} {_fail SCHEMA "legacy keys require SQLite or PostgreSQL"}
    return [_connect $dialect [_adapter $dialect] $options $autobegin $legacy]
}

# The adapter owns driver setup. The core owns the connection after connect returns.
proc ::tpersist::_connect {dialect adapter options autobegin {legacy 0}} {
    variable connections
    variable serial
    try {
        set command [${adapter}::connect $options]
    } trap {TCL WRONGARGS} {message opts} {
        _fail ARGS $message
    }
    try {
        switch -- $dialect {
            mysql {
                # TDBC can negotiate the three-byte "utf8" character set.
                $command evaldirect {SET NAMES utf8mb4}
                $command evaldirect {SET SESSION sql_mode=CONCAT_WS(',',NULLIF(@@session.sql_mode,''),'STRICT_ALL_TABLES')}
            }
            sqlite {
                # REPLACE must run the deletion trigger for the displaced row.
                $command allrows {PRAGMA recursive_triggers = ON} {}
            }
        }
    } on error {message opts} {
        catch {$command close}
        return -options $opts $message
    }
    set handle tpersist:db[incr serial]
    dict set connections $handle [dict create command $command dialect $dialect \
        transaction 0 savepoints {} autobegin $autobegin legacy_keys $legacy]
    return $handle
}

# Close and unregister a connection.
proc ::tpersist::db_disconnect {handle} {
    variable connections
    set c [_connection $handle]
    [dict get $c command] close
    dict unset connections $handle
    return
}

# Let adapters validate a borrowed connection without accessing driver internals.
proc ::tpersist::db_dialect {handle} {
    return [dict get [_connection $handle] dialect]
}

# Always supply a dictionary: TDBC must never look up bind variables in a
# caller's scope. Statements and result sets remain owned by this adapter.
proc ::tpersist::_raw {handle sql {params {}}} {
    set db [dict get [_connection $handle] command]
    set statement [$db prepare $sql]
    try {
        set rs [$statement execute $params]
        try { return [$rs allrows -as dicts] } finally { $rs close }
    } finally { $statement close }
}

# Compile, bind, and execute a statement through TDBC.
proc ::tpersist::_prepare {handle statement options} {
    set c [_connection $handle]
    if {[llength $options] % 2} { _fail ARGS "execution options must be name/value pairs" }
    foreach {key value} $options {
        if {$key ni {-params -nulls -prefix}} { _fail ARGS "unknown execution option: $key" }
    }
    set compiled [db_compile $statement -dialect [dict get $c dialect] {*}$options]
    if {[llength [dict get $compiled required]]} {
        _fail PARAMETER "missing parameters: [join [dict get $compiled required] {, }]"
    }
    if {[dict get $c autobegin] && ![dict get $c transaction]} { db_begin $handle }
    set command [[dict get $c command] prepare [dict get $compiled sql]]
    try {
        dict for {name type} [dict get $compiled types] {
            if {$type eq "auto"} continue
            # Preserve decimal text across the MySQL driver; the compiler's
            # explicit CAST supplies precision and scale on the server.
            if {$type eq "decimal" && [dict get $c dialect] eq "mysql"} { set type text }
            set type [dict get {text varchar integer bigint bigint bigint real double \
                double double boolean bit binary varbinary decimal decimal \
                date date timestamp timestamp} $type]
            $command paramtype $name $type
        }
        set rs [$command execute [dict get $compiled params]]
        try {
            lassign [_result_columns $rs [dict get $c dialect]] columns hidden
        } on error {message opts} {
            $rs close
            return -options $opts $message
        }
        return [list $command $rs $columns $hidden]
    } on error {message opts} {
        catch {$command close}
        return -options $opts $message
    }
}

# Keep driver metadata in projection order, excluding PostgreSQL's private
# generated search columns even when a wildcard selects them.
proc ::tpersist::_result_columns {rs dialect} {
    set columns [$rs columns]
    set hidden {}
    if {$dialect eq "postgresql"} {
        set pattern {^__tpfts_column_[0-9a-f]{16}(?:#[0-9]+)?$}
        set hidden [lsearch -all -inline -regexp $columns $pattern]
        set columns [lsearch -all -inline -not -regexp $columns $pattern]
    }
    if {[llength $columns] != [llength [lsort -unique $columns]]} {
        _fail COLUMNS "duplicate result column names; use db_alias to give them unique names"
    }
    return [list $columns $hidden]
}

proc ::tpersist::db_execute {handle statement args} {
    set rows {}
    _read_rows $handle row $statement $args {lappend rows $row} columns rowcount
    return [dict create columns $columns rows $rows rowcount $rowcount]
}

# Visit each row while preserving Tcl loop control.
proc ::tpersist::db_foreach_row {handle varName statement args} {
    if {![llength $args]} { _fail ARGS "expected a row-processing script" }
    set options [lrange $args 0 end-1]
    if {[llength $options] % 2} { _fail ARGS "execution options must be name/value pairs" }
    set columnsVar {}
    if {[dict exists $options -columnsvariable]} {
        set columnsVar [dict get $options -columnsvariable]
        dict unset options -columnsvariable
    }
    tailcall ::tpersist::_read_rows $handle $varName $statement $options [lindex $args end] $columnsVar {}
}

proc ::tpersist::_read_rows {handle varName statement options script columnsVar rowcountVar} {
    upvar 1 $varName row
    if {$columnsVar ne {}} {upvar 1 $columnsVar columns}
    if {$rowcountVar ne {}} {upvar 1 $rowcountVar rowcount}
    set dialect [db_dialect $handle]
    lassign [_prepare $handle $statement $options] command rs names hidden
    set count 0
    try {
        set columns $names
        if {$rowcountVar ne {}} {
            set rowcount [expr {[dict get $statement kind] eq "select" ? -1 : [$rs rowcount]}]
        }
        while {1} {
            while {[$rs nextdict row]} {
                if {[llength $hidden]} {set row [dict remove $row {*}$hidden]}
                incr count
                set code [catch {uplevel 1 $script} result opts]
                switch -- $code {
                    0 - 4 { continue }
                    3 { return $count }
                    2 {
                        dict incr opts -level
                        return -options $opts $result
                    }
                    default { return -options $opts $result }
                }
            }
            # SQLite TDBC reports statements executed internally by FTS5 as
            # result-set boundaries, including before and between user rows.
            if {$dialect ne "sqlite" || ![$rs nextresults]} {break}
            lassign [_result_columns $rs $dialect] names hidden
            if {[llength $names]} {set columns $names}
        }
    } finally {
        try { $rs close } finally { $command close }
    }
    return $count
}

# Start an explicit transaction.
proc ::tpersist::db_begin {handle} {
    variable connections
    set c [_connection $handle]
    if {[dict get $c transaction]} { _fail TRANSACTION "transaction already active; use a savepoint or db_transaction" }
    [dict get $c command] begintransaction
    dict set connections $handle transaction 1
    return
}

# Commit the active transaction and clear its savepoints.
proc ::tpersist::db_commit {handle} {
    variable connections
    set c [_connection $handle]
    if {![dict get $c transaction]} { _fail TRANSACTION "no active transaction" }
    [dict get $c command] commit
    dict set connections $handle transaction 0
    dict set connections $handle savepoints {}
    return
}

# Roll back the active transaction and clear its savepoints.
proc ::tpersist::db_rollback {handle} {
    variable connections
    set c [_connection $handle]
    if {![dict get $c transaction]} { _fail TRANSACTION "no active transaction" }
    [dict get $c command] rollback
    dict set connections $handle transaction 0
    dict set connections $handle savepoints {}
    return
}

# Create a named savepoint in the active transaction.
proc ::tpersist::_transactionCommand {handle sql} {
    set c [_connection $handle]
    # MySQL excludes SAVEPOINT commands from its prepared statement protocol.
    # These commands contain only library SQL and quoted identifiers, no values.
    if {[dict get $c dialect] eq "mysql"} {
        [dict get $c command] evaldirect $sql
    } else {
        _raw $handle $sql
    }
}

proc ::tpersist::db_savepoint {handle name} {
    variable connections
    set c [_connection $handle]
    if {![dict get $c transaction]} { _fail TRANSACTION "savepoint requires an active transaction" }
    set stack [dict get $c savepoints]
    if {$name in $stack} { _fail TRANSACTION "savepoint name is already active" }
    _transactionCommand $handle "SAVEPOINT [_quote $name [dict get $c dialect]]"
    lappend stack $name
    dict set connections $handle savepoints $stack
    return
}

# Require savepoints to be closed in reverse order.
proc ::tpersist::_savepointTop {handle name} {
    set c [_connection $handle]
    set stack [dict get $c savepoints]
    if {![llength $stack] || [lindex $stack end] ne $name} {
        _fail TRANSACTION "savepoints must be released or rolled back in reverse creation order"
    }
    return $c
}

# Undo changes made since the named savepoint.
proc ::tpersist::db_rollback_to {handle name} {
    set c [_savepointTop $handle $name]
    _transactionCommand $handle "ROLLBACK TO SAVEPOINT [_quote $name [dict get $c dialect]]"
    return
}

# Release the most recent savepoint.
proc ::tpersist::db_release {handle name} {
    variable connections
    set c [_savepointTop $handle $name]
    _transactionCommand $handle "RELEASE SAVEPOINT [_quote $name [dict get $c dialect]]"
    dict set connections $handle savepoints [lrange [dict get $c savepoints] 0 end-1]
    return
}

# Commit successful scripts or roll back on errors.
proc ::tpersist::db_transaction {handle script} {
    variable serial
    set nested [dict get [_connection $handle] transaction]
    if {$nested} {
        set name tpersist_scope_[incr serial]
        db_savepoint $handle $name
    } else { db_begin $handle }
    set code [catch {uplevel 1 $script} result opts]
    # A plain return commits, but return -code error/custom is a failure even
    # though catch initially reports TCL_RETURN. Preserve its eventual code.
    set successful [expr {$code in {0 3 4} || ($code == 2 && [dict get $opts -code] in {0 2 3 4})}]
    if {$successful} {
        set commitCode [catch {
            if {$nested} { db_release $handle $name } else { db_commit $handle }
        } commitResult commitOpts]
        if {$commitCode} {
            set successful 0
            set code $commitCode; set result $commitResult; set opts $commitOpts
        }
    }
    if {!$successful} {
        # Preserve the original error even when a driver has already rolled back.
        catch {
            if {$nested} {
                db_rollback_to $handle $name
                db_release $handle $name
            } else { db_rollback $handle }
        }
    }
    if {$code in {2 3 4}} { dict incr opts -level }
    return -options $opts $result
}
