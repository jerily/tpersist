/**
 * Copyright Jerily LTD. All Rights Reserved.
 * SPDX-FileCopyrightText: 2026 Neofytos Dimitriou (neo@jerily.cy)
 * SPDX-License-Identifier: MIT.
 */
#include "internal.h"
#if TCL_MAJOR_VERSION < 9
#include <tclTomMath.h>
#endif

/* Tcl 8.6's wide conversion can truncate a bignum. Canonicalize through the
 * public bignum API and check the signed SQL integer range before converting.
 * Tcl_NewBignumObj takes ownership, including cleanup on every error path. */
int TpWideInt(TpContext *c, Tcl_Obj *o, Tcl_WideInt *value) {
#if TCL_MAJOR_VERSION >= 9
    return Tcl_GetWideIntFromObj(c->interp,o,value);
#else
    mp_int big;
    if (Tcl_GetBignumFromObj(c->interp,o,&big)!=TCL_OK) return TCL_ERROR;
    Tcl_Obj *canonical=TpOwn(c,Tcl_NewBignumObj(&big));
    const char *s=Tcl_GetString(canonical);
    int negative=*s=='-';
    if(negative) s++;
    size_t length=strlen(s);
    if(length>19 || (length==19 && strcmp(s,negative?"9223372036854775808":"9223372036854775807")>0))
        return TpError(c,"TYPE","integer is outside the signed 64-bit range");
    return Tcl_GetWideIntFromObj(c->interp,canonical,value);
#endif
}

int TpIsNode(Tcl_Obj *o) {
    Tcl_Obj *key = Tcl_NewStringObj("node", -1), *v = NULL;
    Tcl_IncrRefCount(key);
    int ok = Tcl_DictObjGet(NULL, o, key, &v) == TCL_OK && v != NULL;
    Tcl_DecrRefCount(key);
    return ok;
}

Tcl_Obj *TpColumn(TpContext *c, Tcl_Obj *o) {
    if (TpIsNode(o)) return o;
    Tcl_Obj *d = TpNode(c, "col");
    TpPut(c, d, "name", o);
    return d;
}

Tcl_Obj *TpTable(TpContext *c, Tcl_Obj *o) {
    if (TpIsNode(o)) return o;
    Tcl_Obj *d = TpNode(c, "table");
    Tcl_Obj *key=TpStr(c,"kind"), *kind=NULL;
    if (Tcl_DictObjGet(NULL,o,key,&kind)==TCL_OK && kind && !strcmp(Tcl_GetString(kind),"table_def")) {
        Tcl_Obj *name=TpGet(c,o,"name"), *schema=TpGet(c,o,"schema");
        if(name) {
            TpPut(c,d,"name",name);
            if(schema) TpPut(c,d,"schema",schema);
            return d;
        }
    }
    TpPut(c, d, "name", o);
    return d;
}

static int contains(const char *items, const char *item) {
    size_t n = strlen(item);
    const char *p = items;
    while (*p) {
        const char *end = strchr(p, ' ');
        size_t size = end ? (size_t)(end-p) : strlen(p);
        if (size == n && !memcmp(p, item, n)) return 1;
        p += size;
        if (*p) p++;
    }
    return 0;
}

static int build(TpContext *c, const char *cmd, int objc, Tcl_Obj *const v[], Tcl_Obj **out) {
    Tcl_Obj *d, *x, *kind;
    const char *k;
#define ARGS(lo,hi,usage) do { if (objc < (lo) || objc > (hi)) { Tcl_WrongNumArgs(c->interp,1,v,usage); return TCL_ERROR; } } while (0)
#define OPT(i) Tcl_GetString(v[i])
    if (!strcmp(cmd,"col") || !strcmp(cmd,"table")) {
        ARGS(2,6,"name ?-table qualifier? / name ?-schema schema? ?-as alias?");
        if (objc % 2 != 0) return TpError(c,"ARGS","options must be name/value pairs");
        d = TpNode(c,cmd); TpPut(c,d,"name",v[1]);
        for (int i=2;i<objc;i+=2) {
            const char *key = NULL;
            if (!strcmp(cmd,"col") && !strcmp(OPT(i),"-table")) key="table";
            if (!strcmp(cmd,"table") && !strcmp(OPT(i),"-schema")) key="schema";
            if (!strcmp(cmd,"table") && !strcmp(OPT(i),"-as")) key="alias";
            if (!key) return TpError(c,"ARGS","unknown identifier option");
            TpPut(c,d,key,v[i+1]);
        }
    } else if (!strcmp(cmd,"star")) {
        ARGS(1,2,"?table?"); d=TpNode(c,"star");
        if (objc==2) TpPut(c,d,"table",v[1]);
    } else if (!strcmp(cmd,"null")) {
        ARGS(1,1,""); d=TpNode(c,"null");
    } else if (!strcmp(cmd,"value") || !strcmp(cmd,"param")) {
        ARGS(2,4,"value ?-type type?");
        if (objc!=2 && (objc!=4 || strcmp(OPT(2),"-type"))) return TpError(c,"ARGS","expected -type type");
        d=TpNode(c,cmd);
        TpPut(c,d,!strcmp(cmd,"param")?"name":"value",v[1]);
        TpPut(c,d,"type",objc==4?v[3]:TpStr(c,"auto"));
    } else if (contains("eq ne lt le gt ge like match match_score add sub mul div",cmd)) {
        ARGS(3,3,"leftExpression rightExpression"); d=TpNode(c,cmd);
        TpPut(c,d,"left",v[1]); TpPut(c,d,"right",v[2]);
    } else if (!strcmp(cmd,"in") || !strcmp(cmd,"not_in")) {
        ARGS(3,3,"expression expressionList"); d=TpNode(c,cmd);
        TpPut(c,d,"expr",v[1]); TpPut(c,d,"items",v[2]);
    } else if (contains("and or coalesce",cmd)) {
        if (!strcmp(cmd,"coalesce")) {
            ARGS(3,INT_MAX,"expression expression ?expression ...?");
        } else {
            ARGS(2,INT_MAX,"expression ?expression ...?");
        }
        d=TpNode(c,cmd);
        TpPut(c,d,"items",TpOwn(c,Tcl_NewListObj(objc-1,v+1)));
    } else if (contains("not is_null is_not_null asc desc sum avg min max",cmd)) {
        ARGS(2,2,"expression"); d=TpNode(c,cmd); TpPut(c,d,"expr",v[1]);
    } else if (!strcmp(cmd,"count")) {
        ARGS(1,2,"?expression?"); d=TpNode(c,cmd);
        TpPut(c,d,"expr",objc==2?v[1]:TpNode(c,"star"));
    } else if (!strcmp(cmd,"scalar")) {
        ARGS(2,2,"selectStatement");
        d=TpNode(c,"scalar");
        TpPut(c,d,"select",v[1]);
    } else if (!strcmp(cmd,"alias")) {
        ARGS(3,3,"expression name"); d=TpNode(c,cmd);
        TpPut(c,d,"expr",v[1]); TpPut(c,d,"name",v[2]);
    } else if (!strcmp(cmd,"cte")) {
        ARGS(3,5,"name selectStatement ?-columns columnList?");
        if (objc != 3 && (objc != 5 || strcmp(OPT(3),"-columns")))
            return TpError(c,"ARGS","expected -columns columnList");
        d=TpDict(c);
        TpPut(c,d,"name",v[1]);
        TpPut(c,d,"query",v[2]);
        if (objc == 5) TpPut(c,d,"columns",v[4]);
    } else if (contains("select insert update delete",cmd)) {
        ARGS(2,4,"?table? ?-columns columnList?");
        int isSelect = !strcmp(cmd,"select");
        int tableless = isSelect && objc == 3 && !strcmp(OPT(1),"-columns");
        if (!tableless && objc != 2 && (!isSelect || objc != 4 || strcmp(OPT(2),"-columns")))
            return TpError(c,"ARGS","expected a table or SELECT projection list");
        d=TpDict(c); TpPut(c,d,"version",TpInt(c,1)); TpPut(c,d,"kind",TpStr(c,cmd));
        if (!tableless) TpPut(c,d,"table",TpTable(c,v[1]));
        if (isSelect) {
            Tcl_Obj *cols=TpList(c);
            if (objc > 2) {
                TpSize n; Tcl_Obj **items;
                if (Tcl_ListObjGetElements(c->interp,v[objc-1],&n,&items)!=TCL_OK) return TCL_ERROR;
                if (!n) return TpError(c,"VALIDATION","select requires at least one column");
                for (TpSize i=0;i<n;i++) Tcl_ListObjAppendElement(NULL,cols,TpColumn(c,items[i]));
            } else Tcl_ListObjAppendElement(NULL,cols,TpNode(c,"star"));
            TpPut(c,d,"columns",cols);
        }
    } else {
        ARGS(2,INT_MAX,"statement ?arguments ...?");
        kind=TpGet(c,v[1],"kind"); x=TpGet(c,v[1],"version");
        int version;
        if (!kind || !x || Tcl_GetIntFromObj(NULL,x,&version)!=TCL_OK || version!=1)
            return TpError(c,"VALIDATION","expected a version 1 statement dictionary");
        k=Tcl_GetString(kind);
        if (!contains("select insert update delete",k)) return TpError(c,"VALIDATION","unknown statement kind");
        if (TpGet(c,v[1],"union") && !contains("with union order_by limit offset clear",cmd))
            return TpError(c,"VALIDATION","clause is not valid on a UNION result");
        d=TpOwn(c,Tcl_DuplicateObj(v[1]));
        if (!strcmp(cmd,"with")) {
            ARGS(3,4,"selectStatement cteList ?-recursive?");
            if (strcmp(k,"select")) return TpError(c,"VALIDATION","WITH requires a SELECT");
            if (objc == 4 && strcmp(OPT(3),"-recursive")) return TpError(c,"ARGS","expected -recursive");
            TpPut(c,d,"with",v[2]);
            Tcl_DictObjRemove(NULL,d,TpStr(c,"recursive"));
            if (objc == 4) TpPut(c,d,"recursive",TpInt(c,1));
        } else if (!strcmp(cmd,"union")) {
            ARGS(3,4,"leftSelect rightSelect ?-all?");
            Tcl_Obj *rightKind=TpGet(c,v[2],"kind");
            if (strcmp(k,"select") || !rightKind || strcmp(Tcl_GetString(rightKind),"select"))
                return TpError(c,"VALIDATION","UNION requires two SELECTs");
            if (objc == 4 && strcmp(OPT(3),"-all")) return TpError(c,"ARGS","expected -all");
            Tcl_Obj *operands=TpDict(c);
            TpPut(c,operands,"left",v[1]);
            TpPut(c,operands,"right",v[2]);
            TpPut(c,operands,"all",TpInt(c,objc == 4));
            d=TpDict(c);
            TpPut(c,d,"version",TpInt(c,1));
            TpPut(c,d,"kind",TpStr(c,"select"));
            TpPut(c,d,"union",operands);
        } else if (!strcmp(cmd,"where") || !strcmp(cmd,"having")) {
            ARGS(3,3,"statement predicate");
            if ((!strcmp(cmd,"where") && !contains("select update delete",k)) ||
                (!strcmp(cmd,"having") && strcmp(k,"select"))) return TpError(c,"VALIDATION","clause is not valid for this statement");
            Tcl_Obj *old=TpGet(c,d,cmd), *items=old?TpOwn(c,Tcl_DuplicateObj(old)):TpList(c);
            if (Tcl_ListObjAppendElement(c->interp,items,v[2])!=TCL_OK) return TCL_ERROR;
            TpPut(c,d,cmd,items);
        } else if (contains("order_by group_by returning",cmd)) {
            ARGS(3,INT_MAX,"statement expression ?expression ...?");
            if ((!strcmp(cmd,"returning") && !contains("insert update delete",k)) ||
                (strcmp(cmd,"returning") && strcmp(k,"select"))) return TpError(c,"VALIDATION","clause is not valid for this statement");
            Tcl_Obj *old=TpGet(c,d,cmd), *items=old?TpOwn(c,Tcl_DuplicateObj(old)):TpList(c);
            for (int i=2;i<objc;i++) if (Tcl_ListObjAppendElement(c->interp,items,TpColumn(c,v[i]))!=TCL_OK) return TCL_ERROR;
            TpPut(c,d,cmd,items);
        } else if (contains("limit offset distinct",cmd)) {
            ARGS(3,3,"statement value");
            if (strcmp(k,"select")) return TpError(c,"VALIDATION","clause requires a select statement");
            if (!strcmp(cmd,"distinct")) {
                int b; if(Tcl_GetBooleanFromObj(c->interp,v[2],&b)!=TCL_OK) return TCL_ERROR;
                TpPut(c,d,cmd,TpInt(c,b));
            } else {
                Tcl_WideInt n; if(TpWideInt(c,v[2],&n)!=TCL_OK) return TCL_ERROR;
                if(n<0) return TpError(c,"VALIDATION","limit and offset must be nonnegative integers");
                TpPut(c,d,cmd,TpInt(c,n));
            }
        } else if (!strcmp(cmd,"insert_rows")) {
            ARGS(3,4,"insertStatement rowDictionaries ?-expressions?");
            if (strcmp(k,"insert") || TpGet(c,d,"values") || TpGet(c,d,"insert_select") || TpGet(c,d,"rows"))
                return TpError(c,"VALIDATION","insert_rows requires an insert without a source");
            if (objc==4 && strcmp(OPT(3),"-expressions")) return TpError(c,"ARGS","expected -expressions");
            TpSize count, width;
            Tcl_Obj **rows, *items=TpList(c);
            if (Tcl_ListObjGetElements(c->interp,v[2],&count,&rows)!=TCL_OK) return TCL_ERROR;
            if (!count) return TpError(c,"VALIDATION","insert_rows requires at least one row");
            if (Tcl_DictObjSize(c->interp,rows[0],&width)!=TCL_OK) return TCL_ERROR;
            for (TpSize i=0;i<count;i++) {
                TpSize n;
                if (Tcl_DictObjSize(c->interp,rows[i],&n)!=TCL_OK) return TCL_ERROR;
                if (!n || n!=width) return TpError(c,"VALIDATION","expected identical nonempty row columns");
                Tcl_DictSearch search;
                Tcl_Obj *key, *val, *row=objc==4?rows[i]:TpDict(c);
                int done;
                if (Tcl_DictObjFirst(c->interp,rows[i],&search,&key,&val,&done)!=TCL_OK) return TCL_ERROR;
                while (!done) {
                    Tcl_Obj *field=NULL;
                    Tcl_DictObjGet(NULL,rows[0],key,&field);
                    if (!field) {
                        Tcl_DictObjDone(&search);
                        return TpError(c,"VALIDATION","expected identical nonempty row columns");
                    }
                    if (objc==3) {
                        Tcl_Obj *node=TpNode(c,"value");
                        TpPut(c,node,"value",val);
                        TpPut(c,node,"type",TpStr(c,"auto"));
                        Tcl_DictObjPut(NULL,row,key,node);
                    }
                    Tcl_DictObjNext(&search,&key,&val,&done);
                }
                Tcl_DictObjDone(&search);
                if (Tcl_ListObjAppendElement(c->interp,items,row)!=TCL_OK) return TCL_ERROR;
            }
            TpPut(c,d,"rows",items);
        } else if (!strcmp(cmd,"insert_select")) {
            ARGS(4,4,"insertStatement columnList selectStatement");
            if (strcmp(k,"insert") || TpGet(c,d,"values") || TpGet(c,d,"rows"))
                return TpError(c,"VALIDATION","insert_select requires an insert without values");
            Tcl_Obj *from = TpDict(c);
            TpPut(c,from,"columns",v[2]);
            TpPut(c,from,"select",v[3]);
            TpPut(c,d,"insert_select",from);
        } else if (!strcmp(cmd,"values")) {
            if (TpGet(c,d,"insert_select") || TpGet(c,d,"rows"))
                return TpError(c,"VALIDATION","values cannot be combined with insert_select or insert_rows");
            ARGS(3,4,"statement dictionary ?-expressions?");
            if (!contains("insert update",k)) return TpError(c,"VALIDATION","values requires insert or update");
            if(objc==4 && strcmp(OPT(3),"-expressions")) return TpError(c,"ARGS","expected -expressions");
            Tcl_Obj *old=TpGet(c,d,"values"), *values=old?TpOwn(c,Tcl_DuplicateObj(old)):TpDict(c);
            Tcl_DictSearch search; Tcl_Obj *key,*val; int done;
            if(Tcl_DictObjFirst(c->interp,v[2],&search,&key,&val,&done)!=TCL_OK) return TCL_ERROR;
            while(!done) {
                Tcl_Obj *node=val;
                if(objc==3) { node=TpNode(c,"value"); TpPut(c,node,"value",val); TpPut(c,node,"type",TpStr(c,"auto")); }
                Tcl_DictObjPut(NULL,values,key,node);
                Tcl_DictObjNext(&search,&key,&val,&done);
            }
            Tcl_DictObjDone(&search); TpPut(c,d,"values",values);
        } else if (!strcmp(cmd,"on_conflict")) {
            ARGS(4,5,"statement columnList assignments ?-expressions?");
            if(strcmp(k,"insert")) return TpError(c,"VALIDATION","on_conflict requires insert");
            if(objc==5 && strcmp(OPT(4),"-expressions")) return TpError(c,"ARGS","expected -expressions");
            TpSize count;
            if(Tcl_ListObjLength(c->interp,v[2],&count)!=TCL_OK) return TCL_ERROR;
            if(!count) return TpError(c,"VALIDATION","on_conflict requires at least one target column");
            Tcl_Obj *conflict=TpDict(c), *values=TpDict(c);
            Tcl_DictSearch search; Tcl_Obj *key,*val; int done;
            if(Tcl_DictObjFirst(c->interp,v[3],&search,&key,&val,&done)!=TCL_OK) return TCL_ERROR;
            while(!done) {
                Tcl_Obj *node=val;
                if(objc==4) { node=TpNode(c,"value"); TpPut(c,node,"value",val); TpPut(c,node,"type",TpStr(c,"auto")); }
                Tcl_DictObjPut(NULL,values,key,node);
                Tcl_DictObjNext(&search,&key,&val,&done);
            }
            Tcl_DictObjDone(&search);
            TpPut(c,conflict,"columns",v[2]); TpPut(c,conflict,"values",values);
            TpPut(c,d,"on_conflict",conflict);
        } else if (!strcmp(cmd,"join")) {
            ARGS(4,6,"statement table predicate ?-type inner|left?");
            if(strcmp(k,"select")) return TpError(c,"VALIDATION","join requires select");
            if(objc!=4 && (objc!=6 || strcmp(OPT(4),"-type"))) return TpError(c,"ARGS","expected -type inner|left");
            const char *jt=objc==6?OPT(5):"inner";
            if(!contains("inner left",jt)) return TpError(c,"VALIDATION","join type must be inner or left");
            Tcl_Obj *join=TpDict(c), *old=TpGet(c,d,"joins"), *items=old?TpOwn(c,Tcl_DuplicateObj(old)):TpList(c);
            TpPut(c,join,"table",TpTable(c,v[2])); TpPut(c,join,"on",v[3]); TpPut(c,join,"type",TpStr(c,jt));
            if(Tcl_ListObjAppendElement(c->interp,items,join)!=TCL_OK) return TCL_ERROR;
            TpPut(c,d,"joins",items);
        } else if (!strcmp(cmd,"clear")) {
            ARGS(3,3,"statement clause");
            if(!contains("where having order_by group_by returning limit offset distinct values rows insert_select joins on_conflict with",OPT(2)))
                return TpError(c,"ARGS","unknown clause to clear");
            Tcl_DictObjRemove(NULL,d,v[2]);
            if (!strcmp(OPT(2),"with")) Tcl_DictObjRemove(NULL,d,TpStr(c,"recursive"));
        } else return TpError(c,"ARGS","unknown builder command");
    }
    *out=d;
    return TCL_OK;
#undef ARGS
#undef OPT
}

/* Normalize explicit -expr forms into the existing builder arguments. This
 * keeps mutation/value semantics and the optional OO forwarding layer shared. */
static int expressionArgs(TpContext *c,const char *cmd,int objc,Tcl_Obj *const objv[],int *outc,Tcl_Obj ***outv) {
    int index=2, list=0;
    TpParseMode mode;
    if(!strcmp(cmd,"select")) {
        mode=TP_PARSE_COLUMNS; list=1;
        if (objc == 3 && !strcmp(Tcl_GetString(objv[1]),"-expr")) index=1;
    }
    else if(!strcmp(cmd,"where") || !strcmp(cmd,"having")) mode=TP_PARSE_PREDICATE;
    else if(!strcmp(cmd,"join")) { mode=TP_PARSE_PREDICATE; index=3; }
    else if(!strcmp(cmd,"order_by")) { mode=TP_PARSE_ORDER; list=1; }
    else if(!strcmp(cmd,"group_by")) { mode=TP_PARSE_GROUP; list=1; }
    else if(!strcmp(cmd,"returning")) { mode=TP_PARSE_COLUMNS; list=1; }
    else return TCL_OK;
    if(objc<=index || strcmp(Tcl_GetString(objv[index]),"-expr")) return TCL_OK;
    if((index==2 && objc!=4) || (index==3 && objc!=5 && objc!=7))
        return TpError(c,"ARGS",index==3?"expected statement table -expr expression ?-type inner|left?":"expected table/statement -expr expression");
    Tcl_Obj *parsed=NULL;
    if(TpParseExpression(c,objv[index+1],mode,&parsed)!=TCL_OK) return TCL_ERROR;
    Tcl_Obj *arguments=TpOwn(c,Tcl_NewListObj(objc,objv));
    if(!strcmp(cmd,"select")) {
        Tcl_Obj *replace[]={TpStr(c,"-columns"),parsed};
        if(Tcl_ListObjReplace(c->interp,arguments,index,2,2,replace)!=TCL_OK) return TCL_ERROR;
    } else if(list) {
        TpSize count; Tcl_Obj **elements;
        if(Tcl_ListObjGetElements(c->interp,parsed,&count,&elements)!=TCL_OK) return TCL_ERROR;
        if(count>INT_MAX-2) return TpError(c,"ARGS","too many expressions");
        if(Tcl_ListObjReplace(c->interp,arguments,index,2,count,elements)!=TCL_OK) return TCL_ERROR;
    } else {
        if(Tcl_ListObjReplace(c->interp,arguments,index,2,1,&parsed)!=TCL_OK) return TCL_ERROR;
    }
    TpSize count;
    if(Tcl_ListObjGetElements(c->interp,arguments,&count,outv)!=TCL_OK) return TCL_ERROR;
    *outc=(int)count;
    return TCL_OK;
}

int TpBuilderCmd(ClientData data, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[]) {
    TpContext c={interp,Tcl_NewListObj(0,NULL)};
    Tcl_IncrRefCount(c.arena);
    Tcl_Obj *result=NULL;
    Tcl_Obj **expanded=NULL;
    int code=expressionArgs(&c,(const char *)data,objc,objv,&objc,&expanded);
    if(code==TCL_OK) code=build(&c,(const char *)data,objc,expanded?expanded:objv,&result);
    if(code==TCL_OK) Tcl_SetObjResult(interp,result);
    Tcl_DecrRefCount(c.arena);
    return code;
}
