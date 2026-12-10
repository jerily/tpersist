# Copyright Jerily LTD. All Rights Reserved.
# SPDX-License-Identifier: MIT.

# COLUMN_TYPE includes modifiers (e.g. UNSIGNED) which cannot be discarded.
proc ::tpersist::_mysqlType {native} {
    switch -- $native {
        tinyint(1) {return boolean}
        float {return real}
        int {return integer}
        default {return $native}
    }
}

# INFORMATION_SCHEMA escapes the serialized expression once, and its SQL
# string literals have their own MySQL escapes. Decode one layer at a time.
proc ::tpersist::_mysqlUnescape {text} {
    return [string map [list \\\\ \\ \\' ' \\" \" \\0 \x00 \\n \n \\r \r \\t \t \\b \b \\Z \x1a] $text]
}

proc ::tpersist::_mysqlExpression {serialized} {
    # MySQL's data dictionary exposes the expression's original UTF-8 bytes
    # through a latin1 conversion. Normal text defaults are returned directly.
    set sql [_mysqlUnescape [encoding convertfrom utf-8 [binary decode hex $serialized]]]
    set result {}
    set pattern {_utf8mb4'(?:[^'\\]|\\.|'')*'|`(?:[^`]|``)*`|[[:alnum:]_]+|.}
    foreach token [regexp -all -inline $pattern $sql] {
        if {[string match _utf8mb4'* $token]} {
            set literal [_mysqlUnescape [string range $token 9 end-1]]
            append result ' [string map [list ' ''] $literal] '
        } else {
            append result $token
        }
    }
    return $result
}

proc ::tpersist::_backupMysqlTable {handle schema name virtualJson owned} {
    set params [dict create schema $schema name $name]
    set table [lindex [_raw $handle {SELECT engine AS engine, create_options AS create_options FROM information_schema.tables
        WHERE table_schema=:schema AND table_name=:name AND table_type='BASE TABLE'} $params] 0]
    if {$table eq {} || [dict get $table engine] ne "InnoDB" ||
        [string match *partitioned* [dict get $table create_options]] ||
        [llength [_raw $handle {SELECT 1 FROM information_schema.triggers WHERE event_object_schema=:schema AND event_object_table=:name} $params]]} {
        _fail UNSUPPORTED "table $name uses MySQL DDL outside the portable schema format"
    }
    set defaultCollation [dict get [lindex [_raw $handle {SHOW SESSION VARIABLES LIKE 'default_collation_for_utf8mb4'}] 0] Value]
    set columns {}; set identity {}
    foreach row [_raw $handle {SELECT column_name AS column_name, column_type AS column_type, character_set_name AS character_set_name,
            collation_name AS collation_name, column_default AS column_default, HEX(CONVERT(column_default USING latin1)) AS expression_bytes,
            is_nullable AS is_nullable, extra AS extra FROM information_schema.columns
            WHERE table_schema=:schema AND table_name=:name ORDER BY ordinal_position} $params] {
        set column [dict get $row column_name]
        if {[dict exists $owned $column] && [dict get $owned $column] eq "column"} continue
        set extra [dict get $row extra]
        if {$extra ni {{} auto_increment DEFAULT_GENERATED} ||
            ([dict exists $row character_set_name] && ([dict get $row character_set_name] ne "utf8mb4" ||
             [dict get $row collation_name] ne $defaultCollation))} {
            _fail UNSUPPORTED "unsupported MySQL attributes on $name.$column"
        }
        set spec [_backupType [_mysqlType [dict get $row column_type]]]
        set type [lindex [dict get $spec type] 1]
        if {[dict get $row is_nullable] eq "NO"} {dict set spec not_null {BOOL 1}}
        if {$extra eq "auto_increment"} {
            set identity $column
            dict set spec auto_increment {BOOL 1}
            dict set spec primary_key {BOOL 1}
        }
        if {[dict exists $row column_default]} {
            set value [dict get $row column_default]
            if {$extra eq "DEFAULT_GENERATED"} {
                if {$type eq "text" && [regexp {^0x((?:[0-9a-fA-F]{2})+)$} $value -> hex]} {
                    set value [encoding convertfrom utf-8 [binary decode hex $hex]]
                } elseif {$type eq "text" && [regexp {^'((?:[^']|'')*)'$} [_mysqlExpression [dict get $row expression_bytes]] -> literal]} {
                    set value [string map [list '' '] $literal]
                } else {_fail UNSUPPORTED "expression default on $name.$column"}
            }
            if {$type in {text varchar date timestamp}} {
                dict set spec default [list S $value]
            } else {
                dict set spec default [_backupDefault $value $type mysql]
            }
        }
        dict set columns $column [list M $spec]
    }

    foreach row [_raw $handle {SELECT tc.constraint_name AS constraint_name,tc.enforced AS enforced,HEX(CONVERT(cc.check_clause USING latin1)) AS check_clause
        FROM information_schema.table_constraints tc JOIN information_schema.check_constraints cc
        USING (constraint_schema,constraint_name) WHERE tc.table_schema=:schema AND tc.table_name=:name AND tc.constraint_type='CHECK'} $params] {
        set expression [_mysqlExpression [dict get $row check_clause]]
        set matches {}
        if {[dict get $row enforced] eq "YES" && ![catch {db_expr $expression} ast] && [catch {_checkSql $ast {} sqlite}]} {
            foreach column [dict keys $columns] {
                if {![catch {_checkSql $ast $column sqlite} portable]} {lappend matches [list $column $portable]}
            }
        }
        if {[llength $matches] != 1} {_fail UNSUPPORTED "unsupported MySQL check [dict get $row constraint_name] on $name"}
        lassign [lindex $matches 0] column check
        set spec [lindex [dict get $columns $column] 1]
        if {[dict exists $spec check]} {_fail UNSUPPORTED "multiple checks on $name.$column"}
        dict set spec check [list S $check]
        dict set columns $column [list M $spec]
    }

    set groups {}
    foreach row [_raw $handle {SELECT k.constraint_name AS constraint_name,k.column_name AS column_name,k.referenced_table_schema AS referenced_table_schema,
        k.referenced_table_name AS referenced_table_name,k.referenced_column_name AS referenced_column_name,r.update_rule AS update_rule,r.delete_rule AS delete_rule FROM information_schema.key_column_usage k
        JOIN information_schema.referential_constraints r USING (constraint_schema,constraint_name,table_name)
        WHERE k.table_schema=:schema AND k.table_name=:name ORDER BY k.constraint_name,k.ordinal_position} $params] {
        dict lappend groups [dict get $row constraint_name] $row
    }
    set foreign {}; set foreignColumns {}
    dict for {constraint rows} $groups {
        set row [lindex $rows 0]
        if {[dict get $row referenced_table_schema] ne $schema} {_fail UNSUPPORTED "cross-database foreign key on $name"}
        set names [lmap part $rows {dict get $part column_name}]
        lappend foreignColumns $names
        set fk [dict create table [list S [dict get $row referenced_table_name]] columns [_jsonStrings $names] \
            referenced_columns [_jsonStrings [lmap part $rows {dict get $part referenced_column_name}]] \
            on_delete [list S [string tolower [dict get $row delete_rule]]] on_update [list S [string tolower [dict get $row update_rule]]]]
        lappend foreign [list M $fk]
    }
    set groups {}
    foreach row [_raw $handle {SELECT index_name AS index_name,index_type AS index_type,non_unique AS non_unique,column_name AS column_name,
        collation AS collation,sub_part AS sub_part,is_visible AS is_visible
        FROM information_schema.statistics WHERE table_schema=:schema AND table_name=:name
        ORDER BY index_name,seq_in_index} $params] {
        set index [dict get $row index_name]
        if {[dict exists $owned $index] && [dict get $owned $index] eq "idx"} continue
        if {[dict get $row index_type] ne "BTREE" || [dict exists $row sub_part] ||
            ![dict exists $row column_name] || [dict get $row is_visible] ne "YES"} {
            _fail UNSUPPORTED "unsupported MySQL index $name.$index"
        }
        dict lappend groups $index $row
    }
    if {$identity ne {} && (![dict exists $groups PRIMARY] || [llength [dict get $groups PRIMARY]] != 1 ||
        [dict get [lindex [dict get $groups PRIMARY] 0] column_name] ne $identity)} {
        _fail UNSUPPORTED "AUTO_INCREMENT on $name requires a single-column primary key"
    }
    set result [dict create name [list S $name] columns [list M $columns]]
    set indexes {}; set unique {}
    dict for {index rows} $groups {
        set names {}; set desc {}
        foreach row $rows {
            lappend names [dict get $row column_name]
            if {[dict get $row collation] eq "D"} {lappend desc [dict get $row column_name]}
        }
        if {$index eq "PRIMARY"} {
            if {[llength $desc]} {_fail UNSUPPORTED "descending primary key on $name"}
            if {[llength $names] != 1 || ![dict exists [lindex [dict get $columns [lindex $names 0]] 1] auto_increment]} {
                dict set result primary_key [_jsonStrings $names]
            }
        } elseif {![dict get $row non_unique] && [regexp {^__tpersist_u_[0-9]+$} $index] && ![llength $desc]} {
            lappend unique [_jsonStrings $names]
        } elseif {[regexp {^__tpersist_fk_[0-9]+$} $index] && $names in $foreignColumns && [dict get $row non_unique] && ![llength $desc]} {
            continue
        } else {
            lappend indexes [list M [dict create name [list S $index] columns [_jsonStrings $names] \
                unique [list BOOL [expr {![dict get $row non_unique]}]] descending [_jsonStrings $desc]]]
        }
    }
    if {[llength $unique]} {dict set result unique [list L $unique]}
    if {[llength $indexes]} {dict set result indexes [list L $indexes]}
    if {[llength $foreign]} {dict set result foreign_keys [list L $foreign]}
    if {[dict size $virtualJson]} {dict set result virtual [list M $virtualJson]}
    return [list M $result]
}
