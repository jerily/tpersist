/**
 * Copyright Jerily LTD. All Rights Reserved.
 * SPDX-FileCopyrightText: 2026 Neofytos Dimitriou (neo@jerily.cy)
 * SPDX-License-Identifier: MIT.
 */
#include "internal.h"
#include <math.h>
#include "search_unicode.h"

typedef struct CteScope {
    struct CteScope *outer;
    Tcl_Obj *names;             /* Normalized name -> declaration index. */
    TpSize visible;             /* Earlier declarations visible in this body. */
    int recursive, bodyDepth, selfDepth, selfUsed;
} CteScope;

typedef struct QueryScope {
    Tcl_Obj *statement;
    CteScope *ctes;
    struct QueryScope *outer;
} QueryScope;

typedef struct {
    TpContext c;
    Tcl_DString sql;
    const char *dialect;
    Tcl_Obj *params, *types, *bindings, *nullNames, *required, *named, *used;
    unsigned int serial;
    Tcl_Obj *prefix, *writeTarget, *searchNamed;
    QueryScope *scope;
    CteScope *ctes;
    int queryDepth;
    int conflictUpdate;
    int depth;
} Compiler;

#define ADD(s) Tcl_DStringAppend(&p->sql,(s),-1)
#define TRY(x) do { if ((x)!=TCL_OK) return TCL_ERROR; } while(0)

static Tcl_Obj *required(Compiler *p,Tcl_Obj *d,const char *key) {
    Tcl_Obj *o=TpGet(&p->c,d,key);
    if(!o) { Tcl_SetObjResult(p->c.interp,Tcl_ObjPrintf("missing dictionary field: %s",key)); Tcl_SetErrorCode(p->c.interp,"TPERSIST","VALIDATION",NULL); }
    return o;
}

static int keys(Compiler *p,Tcl_Obj *d,const char *allowed) {
    Tcl_DictSearch search; Tcl_Obj *key,*value; int done;
    if(Tcl_DictObjFirst(p->c.interp,d,&search,&key,&value,&done)!=TCL_OK)
        return TpError(&p->c,"VALIDATION","expected a dictionary");
    while(!done) {
        TpSize len; const char *s=Tcl_GetStringFromObj(key,&len);
        const char *at=allowed; int found=0;
        while(*at) {
            const char *end=strchr(at,' '); size_t n=end?(size_t)(end-at):strlen(at);
            if(n==(size_t)len && !memcmp(s,at,n)) { found=1; break; }
            at+=n; if(*at) at++;
        }
        if(!found) {
            Tcl_DictObjDone(&search);
            Tcl_SetObjResult(p->c.interp,Tcl_ObjPrintf("unknown or inapplicable dictionary field: %s",s));
            Tcl_SetErrorCode(p->c.interp,"TPERSIST","VALIDATION",NULL); return TCL_ERROR;
        }
        Tcl_DictObjNext(&search,&key,&value,&done);
    }
    Tcl_DictObjDone(&search); return TCL_OK;
}

static int validIdentifier(Compiler *p,Tcl_Obj *o) {
    TpSize n; const char *s=Tcl_GetStringFromObj(o,&n);
    if(!n || memchr(s,0,(size_t)n) || strstr(s,"\xc0\x80")) return TpError(&p->c,"VALIDATION","identifiers must be nonempty and contain no NUL characters");
    return TCL_OK;
}

static int identifier(Compiler *p,Tcl_Obj *o) {
    TRY(validIdentifier(p,o));
    TpSize n; const char *s=Tcl_GetStringFromObj(o,&n);
    char quote=!strcmp(p->dialect,"mysql")?'`':'"';
    Tcl_DStringAppend(&p->sql,&quote,1);
    for(TpSize i=0;i<n;i++) {
        Tcl_DStringAppend(&p->sql,s+i,1);
        if(s[i]==quote) Tcl_DStringAppend(&p->sql,&quote,1);
    }
    Tcl_DStringAppend(&p->sql,&quote,1); return TCL_OK;
}

/* The same mapping is used by DDL, catalog discovery and the compiler. */
static int checkPrefix(TpContext *c, Tcl_Obj *prefix) {
    TpSize length;
    const char *s = Tcl_GetStringFromObj(prefix, &length);
    for (TpSize i = 0; i < length; ++i) {
        if ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9')) continue;
        if (s[i] == '_' && i > 0 && i + 1 < length && s[i-1] != '_') continue;
        return TpError(c, "VALIDATION", "prefix must contain lowercase ASCII letters or digits separated by optional single underscores");
    }
    return TCL_OK;
}

static Tcl_Obj *physicalName(TpContext *c, Tcl_Obj *prefix, Tcl_Obj *name) {
    Tcl_Obj *result = TpOwn(c, Tcl_DuplicateObj(prefix));
    Tcl_AppendToObj(result, "__", 2);
    if (name) {
        TpSize length;
        const char *s = Tcl_GetStringFromObj(name, &length);
        if (!length || memchr(s, 0, (size_t)length) || strstr(s, "\xc0\x80")) {
            TpError(c, "VALIDATION", "identifiers must be nonempty and contain no NUL characters");
            return NULL;
        }
        Tcl_AppendObjToObj(result, name);
    }
    if (strlen(Tcl_GetString(result)) > 63) {
        TpError(c, "VALIDATION", "prefixed identifier exceeds 63 bytes");
        return NULL;
    }
    return result;
}

/* Return a physical identifier, or its literal catalog marker if name is omitted. */
int TpPrefixNameCmd(ClientData unused, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[]) {
    (void)unused;
    if (objc != 3 && objc != 4) {
        Tcl_WrongNumArgs(interp, 1, objv, "dialect prefix ?name?");
        return TCL_ERROR;
    }
    TpContext c = {interp, Tcl_NewListObj(0, NULL)};
    Tcl_IncrRefCount(c.arena);
    int code = checkPrefix(&c, objv[2]);
    if (code == TCL_OK) {
        Tcl_Obj *name = objc == 4 ? objv[3] : NULL;
        Tcl_Obj *result = Tcl_GetCharLength(objv[2])
            ? physicalName(&c, objv[2], name)
            : (name ? name : objv[2]);
        if (result) Tcl_SetObjResult(interp, result);
        else code = TCL_ERROR;
    }
    Tcl_DecrRefCount(c.arena);
    return code;
}

static int physicalIdentifier(Compiler *p, Tcl_Obj *name) {
    if (p->prefix) name = physicalName(&p->c, p->prefix, name);
    return name ? identifier(p, name) : TCL_ERROR;
}

static int qualifier(Compiler *p, Tcl_Obj *name) {
    if (!p->prefix || !p->writeTarget) return identifier(p, name);
    const char *qual = Tcl_GetString(name), *target = Tcl_GetString(p->writeTarget);
    int foldCase = strcmp(p->dialect, "postgresql") != 0;
    if (p->conflictUpdate && Tcl_StringCaseMatch(qual, "excluded", foldCase)) return identifier(p, name);
    if (!strcmp(qual, target) || (foldCase && Tcl_GetCharLength(name) == Tcl_GetCharLength(p->writeTarget)
            && !Tcl_UtfNcasecmp(qual, target, Tcl_GetCharLength(name)))) {
        return physicalIdentifier(p, name);
    }
    return identifier(p, name);
}

/* Quoted PostgreSQL names are exact. SQLite folds ASCII identifiers and
 * the portable MySQL spelling uses the same canonical case. */
static Tcl_Obj *cteKey(Compiler *p, Tcl_Obj *name) {
    if (!strcmp(p->dialect,"postgresql")) return name;
    TpSize length;
    const char *s = Tcl_GetStringFromObj(name,&length);
    Tcl_DString key;
    Tcl_DStringInit(&key);
    Tcl_DStringAppend(&key,s,length);
    char *bytes = Tcl_DStringValue(&key);
    for (TpSize i=0; i<length; i++) {
        if (bytes[i]>='A' && bytes[i]<='Z') bytes[i] += 'a'-'A';
    }
    Tcl_Obj *result = TpOwn(&p->c,Tcl_NewStringObj(bytes,length));
    Tcl_DStringFree(&key);
    return result;
}

static CteScope *findCte(Compiler *p, CteScope *scope, Tcl_Obj *name, Tcl_WideInt *index) {
    if (!scope) return NULL;
    Tcl_Obj *key = cteKey(p,name);
    for (; scope; scope=scope->outer) {
        Tcl_Obj *entry=NULL;
        Tcl_DictObjGet(NULL,scope->names,key,&entry);
        if (entry) {
            Tcl_GetWideIntFromObj(NULL,entry,index);
            return scope;
        }
    }
    return NULL;
}

enum { WRITE_TABLE, READ_TABLE, NULLABLE_TABLE };

static int table(Compiler *p,Tcl_Obj *d,int role) {
    TRY(keys(p,d,"node name schema alias"));
    Tcl_Obj *node=required(p,d,"node"), *name=required(p,d,"name");
    if(!node || !name) return TCL_ERROR;
    if(strcmp(Tcl_GetString(node),"table")) return TpError(&p->c,"VALIDATION","expected a table expression");
    Tcl_Obj *schema=TpGet(&p->c,d,"schema"), *alias=TpGet(&p->c,d,"alias");
    Tcl_WideInt index;
    CteScope *cte = !schema && role != WRITE_TABLE ? findCte(p,p->ctes,name,&index) : NULL;
    if (cte) {
        if (index >= cte->visible) {
            if (index != cte->visible || p->queryDepth != cte->selfDepth)
                return TpError(&p->c,"VALIDATION","forward or misplaced recursive CTE reference");
            if (role == NULLABLE_TABLE || cte->selfUsed)
                return TpError(&p->c,"VALIDATION","recursive CTE requires one non-nullable self-reference");
            cte->selfUsed=1;
        }
        TRY(identifier(p,name));
    } else {
        Tcl_Obj *physical = p->prefix ? physicalName(&p->c,p->prefix,name) : name;
        if (!physical) return TCL_ERROR;
        if (!schema && p->prefix && findCte(p,p->ctes,physical,&index))
            return TpError(&p->c,"VALIDATION","CTE name collides with a prefixed table name");
        if(schema) { TRY(identifier(p,schema)); ADD("."); }
        TRY(identifier(p,physical));
        if(p->prefix && role != WRITE_TABLE && !alias) alias=name;
    }
    if(alias) {
        if(role == WRITE_TABLE) return TpError(&p->c,"UNSUPPORTED","table aliases on write statements are not supported");
        ADD(" AS "); TRY(identifier(p,alias));
    }
    return TCL_OK;
}

static int validType(Compiler *p,const char *type) {
    static const char *types[]={"auto","text","integer","bigint","real","double","boolean","binary","decimal","date","timestamp",NULL};
    for(int i=0;types[i];i++) if(!strcmp(types[i],type)) return TCL_OK;
    return TpError(&p->c,"TYPE","unknown parameter type");
}

static Tcl_Obj *convert(Compiler *p,Tcl_Obj *value,const char *type) {
    TpContext *c=&p->c;
    if(!strcmp(type,"integer") || !strcmp(type,"bigint")) {
        Tcl_WideInt n;
        if(TpWideInt(c,value,&n)!=TCL_OK) return NULL;
        return TpInt(c,n);
    }
    if(!strcmp(type,"boolean")) {
        int b; if(Tcl_GetBooleanFromObj(c->interp,value,&b)!=TCL_OK) return NULL;
        return TpOwn(c,Tcl_NewBooleanObj(b));
    }
    if(!strcmp(type,"real") || !strcmp(type,"double")) {
        double v; if(Tcl_GetDoubleFromObj(c->interp,value,&v)!=TCL_OK) return NULL;
        if(!isfinite(v)) { TpError(c,"TYPE","nonfinite floating-point values are not supported"); return NULL; }
        return TpOwn(c,Tcl_NewDoubleObj(v));
    }
    if(!strcmp(type,"binary")) {
        TpSize n; unsigned char *bytes=Tcl_GetByteArrayFromObj(value,&n);
        return TpOwn(c,Tcl_NewByteArrayObj(bytes,n));
    }
    if(!strcmp(type,"auto")) return value;
    TpSize n; const char *s=Tcl_GetStringFromObj(value,&n);
    return TpOwn(c,Tcl_NewStringObj(s,n));
}

/* MySQL needs an explicit scale: CAST(... AS DECIMAL) otherwise rounds to an
 * integer. Derive it from the bound text without converting through double. */
static int decimalScale(Compiler *p,Tcl_Obj *value,int *scale) {
    *scale=30; /* A missing or NULL parameter has no value to narrow the scale. */
    if(!value) return TCL_OK;
    TpSize len; const char *s=Tcl_GetStringFromObj(value,&len), *end=s+len;
    Tcl_WideInt digits=0, before=0, leading=0, exponent=0;
    int point=0, nonzero=0, negative=0;
    if(s<end && (*s=='+' || *s=='-')) ++s;
    while(s<end) {
        if(*s>='0' && *s<='9') {
            ++digits; if(!point) ++before;
            if(*s!='0') nonzero=1;
            if(!nonzero) ++leading;
            ++s;
        } else if(*s=='.' && !point) { point=1; ++s; }
        else break;
    }
    if(!digits) return TpError(&p->c,"TYPE","invalid decimal value");
    if(s<end && (*s=='e' || *s=='E')) {
        ++s;
        if(s<end && (*s=='+' || *s=='-')) { negative=*s=='-'; ++s; }
        const char *start=s;
        while(s<end && *s>='0' && *s<='9') {
            if(exponent>1000000) return TpError(&p->c,"TYPE","decimal exceeds MySQL precision or scale");
            exponent=exponent*10+(*s++-'0');
        }
        if(s==start) return TpError(&p->c,"TYPE","invalid decimal value");
        if(negative) exponent=-exponent;
    }
    if(s!=end) return TpError(&p->c,"TYPE","invalid decimal value");
    Tcl_WideInt fractional=digits-before-exponent, integral=before-leading+exponent;
    if(fractional<0) fractional=0;
    if(integral<0 || !nonzero) integral=0;
    if(fractional>30 || integral>65-fractional)
        return TpError(&p->c,"TYPE","decimal exceeds MySQL precision or scale");
    *scale=(int)fractional;
    return TCL_OK;
}

/* Establish numeric types before the server prepares the SQL. TDBC's later
 * paramtype hints cannot undo PostgreSQL/MySQL inference from an integer column.
 * Pagination uses bare placeholders because MySQL's LIMIT grammar requires it. */
static int placeholder(Compiler *p,Tcl_Obj *slot,const char *type,int numeric) {
    const char *cast=NULL; char decimal[32];
    if(numeric && !strcmp(p->dialect,"postgresql")) {
        if(!strcmp(type,"decimal")) cast="NUMERIC";
        else if(!strcmp(type,"integer") || !strcmp(type,"bigint")) cast="BIGINT";
        else if(!strcmp(type,"real") || !strcmp(type,"double")) cast="DOUBLE PRECISION";
    } else if(numeric && !strcmp(p->dialect,"mysql") && !strcmp(type,"decimal")) {
        Tcl_Obj *value=NULL; int scale;
        Tcl_DictObjGet(NULL,p->params,slot,&value);
        TRY(decimalScale(p,value,&scale));
        snprintf(decimal,sizeof(decimal),"DECIMAL(65,%d)",scale); cast=decimal;
    }
    if(cast) ADD("CAST(");
    ADD(":"); ADD(Tcl_GetString(slot));
    if(cast) { ADD(" AS "); ADD(cast); ADD(")"); }
    return TCL_OK;
}

/* Full-text engines have their own query grammars. Only Unicode word terms
 * survive this conversion. Quoting each SQLite/PostgreSQL term also makes a
 * word such as OR literal even though it is reserved in those grammars. */
static Tcl_Obj *searchText(Compiler *p, Tcl_Obj *value) {
    TpSize length;
    const Tcl_UniChar *chars = Tcl_GetUnicodeFromObj(value, &length);
    int mysql = !strcmp(p->dialect, "mysql");
    Tcl_Obj *result = TpOwn(&p->c, Tcl_NewObj());
    TpSize start = 0;
    int inTerm = 0, hadTerm = 0;
    for (TpSize i = 0; ; ) {
        TpSize next = i;
        int word = 0;
        if (i < length) {
            int ch = chars[next++];
#if TCL_MAJOR_VERSION < 9
            if (ch >= 0xd800 && ch <= 0xdbff && next < length &&
                    chars[next] >= 0xdc00 && chars[next] <= 0xdfff) {
                ch = 0x10000 + ((ch - 0xd800) << 10) + (chars[next++] - 0xdc00);
            }
#endif
            word = searchWordCharacter(ch);
        }
        if (word && !inTerm) start = i;
        if (!word && inTerm) {
            if (hadTerm) Tcl_AppendToObj(result, mysql ? " " : " OR ", -1);
            if (!mysql) Tcl_AppendToObj(result, "\"", 1);
            Tcl_AppendUnicodeToObj(result, chars + start, i - start);
            if (!mysql) Tcl_AppendToObj(result, "\"", 1);
            hadTerm = 1;
        }
        if (i == length) break;
        inTerm = word;
        i = next;
    }
    /* An empty SQLite MATCH expression is a syntax error; an empty phrase
     * is a valid FTS5 query that matches no documents. */
    if (!hadTerm && !strcmp(p->dialect, "sqlite")) Tcl_AppendToObj(result, "\"\"", 2);
    return result;
}

static int bindValue(Compiler *p,Tcl_Obj *value,Tcl_Obj *name,const char *type,int numeric,int search) {
    TRY(validType(p,type));
    Tcl_Obj *slot=NULL, *priorType=NULL;
    Tcl_Obj *names=search ? p->searchNamed : p->named;
    const char *boundType=search ? "text" : type;
    if(name) {
        TpSize len; const char *s=Tcl_GetStringFromObj(name,&len);
        if(!len || memchr(s,0,(size_t)len)) return TpError(&p->c,"VALIDATION","parameter name must not be empty or contain NUL");
        Tcl_DictObjGet(NULL,p->used,name,&priorType);
        if(priorType && strcmp(Tcl_GetString(priorType),type))
            return TpError(&p->c,"TYPE","repeated named parameter has conflicting types");
        Tcl_DictObjGet(NULL,names,name,&slot);
        if(slot) return placeholder(p,slot,boundType,numeric);
    }
    char buf[48]; snprintf(buf,sizeof(buf),"p%u",++p->serial);
    slot=TpStr(&p->c,buf);
    Tcl_DictObjPut(NULL,p->types,slot,TpStr(&p->c,boundType));
    if(name) {
        Tcl_Obj *nullFlag=NULL;
        Tcl_DictObjPut(NULL,names,name,slot);
        Tcl_DictObjPut(NULL,p->used,name,TpStr(&p->c,type));
        Tcl_DictObjGet(NULL,p->bindings,name,&value);
        Tcl_DictObjGet(NULL,p->nullNames,name,&nullFlag);
        if(nullFlag) value=NULL;
        else if(!value && !priorType) Tcl_ListObjAppendElement(NULL,p->required,name);
    }
    if(value) {
        value=search ? searchText(p,value) : convert(p,value,type);
        if(!value) return TCL_ERROR;
        Tcl_DictObjPut(NULL,p->params,slot,value);
    }
    return placeholder(p,slot,boundType,numeric);
}

static int bind(Compiler *p,Tcl_Obj *value,Tcl_Obj *name,const char *type,int numeric) {
    return bindValue(p,value,name,type,numeric,0);
}

#define PROJECTION TP_PROJECTION
#define ORDERING TP_ORDERING
#define STAR TP_STAR
static int expression(Compiler *p,Tcl_Obj *d,int flags);
typedef struct {
    TpSize count;   /* -1 when no arm supplies a known width. */
    int wildcard;
} ProjectionWidth;

static int statement(Compiler *p,Tcl_Obj *d,int ensureWhere,ProjectionWidth *width);

/* Scalar and INSERT sources must project explicit columns in every arm. */
static int selectSource(Compiler *p, Tcl_Obj *query, TpSize width, int ensureWhere) {
    ProjectionWidth actual;
    TRY(statement(p,query,ensureWhere,&actual));
    if (actual.wildcard) return TpError(&p->c,"VALIDATION","SELECT source requires explicit projections");
    if (actual.count != width) return TpError(&p->c,"VALIDATION","SELECT projection width does not match");
    return TCL_OK;
}

static int searchArgument(Compiler *p, Tcl_Obj *arg) {
    Tcl_Obj *node = required(p,arg,"node");
    if (!node) return TCL_ERROR;
    const char *kind = Tcl_GetString(node);
    int named = !strcmp(kind,"param");
    ADD("COALESCE(");
    if (!strcmp(kind,"null")) {
        TRY(keys(p,arg,"node"));
        ADD("NULL");
    } else {
        if (!named && strcmp(kind,"value"))
            return TpError(&p->c,"VALIDATION","full-text queries require a text literal or parameter");
        TRY(keys(p,arg,named ? "node name type" : "node value type"));
        Tcl_Obj *type = required(p,arg,"type"), *value = required(p,arg,named ? "name" : "value");
        if (!type || !value) return TCL_ERROR;
        const char *t = Tcl_GetString(type);
        if (strcmp(t,"text") && strcmp(t,"auto"))
            return TpError(&p->c,"TYPE","full-text queries require text");
        TRY(bindValue(p,named ? NULL : value,named ? value : NULL,t,0,1));
    }
    ADD(!strcmp(p->dialect,"sqlite") ? ", '\"\"')" : ", '')");
    return TCL_OK;
}

static Tcl_Obj *tableQualifier(Compiler *p,Tcl_Obj *tableRef) {
    Tcl_Obj *alias = TpGet(&p->c,tableRef,"alias");
    return alias ? alias : required(p,tableRef,"name");
}

static int sameQualifier(Compiler *p,Tcl_Obj *left,Tcl_Obj *right) {
    const char *a = Tcl_GetString(left), *b = Tcl_GetString(right);
    if (!strcmp(p->dialect,"postgresql")) return !strcmp(a,b);
    return Tcl_GetCharLength(left) == Tcl_GetCharLength(right)
        && !Tcl_UtfNcasecmp(a,b,Tcl_GetCharLength(left));
}

/* A virtual field belongs to the FROM table unless its qualifier selects
 * another visible table. Nested SELECTs may refer to an enclosing alias. */
static Tcl_Obj *searchTable(Compiler *p,Tcl_Obj *wanted,CteScope **ctes) {
    for (QueryScope *scope = p->scope; scope; scope = scope->outer) {
        Tcl_Obj *base = TpGet(&p->c,scope->statement,"table");
        if (!base) continue;
        *ctes=scope->ctes;
        if (!wanted) return base;
        Tcl_Obj *alias = tableQualifier(p,base);
        if (!alias || sameQualifier(p,alias,wanted)) return alias ? base : NULL;
        Tcl_Obj *joins = TpGet(&p->c,scope->statement,"joins");
        if (!joins) continue;
        TpSize count;
        Tcl_Obj **items;
        if (Tcl_ListObjGetElements(p->c.interp,joins,&count,&items) != TCL_OK) return NULL;
        for (TpSize i = 0; i < count; i++) {
            Tcl_Obj *source = required(p,items[i],"table");
            if (!source) return NULL;
            alias = tableQualifier(p,source);
            if (!alias || sameQualifier(p,alias,wanted)) return alias ? source : NULL;
        }
    }
    TpError(&p->c,"VALIDATION","unknown full-text table qualifier");
    return NULL;
}

/* Share the artifact naming function with the DDL layer. It operates only on
 * identifiers and the role, so compilation never opens a connection. */
static Tcl_Obj *searchName(Compiler *p,Tcl_Obj *base,Tcl_Obj *field,const char *role) {
    Tcl_Obj *args[] = {TpStr(&p->c,"::tpersist::_ftsName"),base,field,TpStr(&p->c,role)};
    if (Tcl_EvalObjv(p->c.interp,4,args,TCL_EVAL_GLOBAL) != TCL_OK) return NULL;
    return TpOwn(&p->c,Tcl_DuplicateObj(Tcl_GetObjResult(p->c.interp)));
}

static int objectName(Compiler *p,Tcl_Obj *schema,Tcl_Obj *name) {
    if (schema) { TRY(identifier(p,schema)); ADD("."); }
    return identifier(p,name);
}

static int searchExpression(Compiler *p,Tcl_Obj *d,int score) {
    TRY(keys(p,d,"node left right"));
    Tcl_Obj *left = required(p,d,"left"), *query = required(p,d,"right");
    if (!left || !query) return TCL_ERROR;
    Tcl_Obj *node = required(p,left,"node"), *field = required(p,left,"name");
    if (!node || !field) return TCL_ERROR;
    if (strcmp(Tcl_GetString(node),"col"))
        return TpError(&p->c,"VALIDATION","full-text search requires a virtual field");
    TRY(keys(p,left,"node name table"));
    Tcl_Obj *qual = TpGet(&p->c,left,"table");
    TRY(validIdentifier(p,field));
    if (qual) TRY(validIdentifier(p,qual));
    /* The expression parser performs structural validation before a SELECT
     * exists. Resolve aliases and physical artifact names during compilation. */
    if (!p->scope) return searchArgument(p,query);
    CteScope *ctes=NULL;
    Tcl_Obj *ref = searchTable(p,qual,&ctes);
    if (!ref) return TCL_ERROR;
    Tcl_Obj *base = required(p,ref,"name"), *outer = tableQualifier(p,ref);
    if (!base || !outer) return TCL_ERROR;
    Tcl_WideInt index;
    if (!TpGet(&p->c,ref,"schema") && findCte(p,ctes,base,&index))
        return TpError(&p->c,"VALIDATION","full-text search requires a physical table");
    if (p->prefix) base = physicalName(&p->c,p->prefix,base);
    if (!base) return TCL_ERROR;

    if (!strcmp(p->dialect,"sqlite")) {
        Tcl_Obj *schema = TpGet(&p->c,ref,"schema");
        Tcl_Obj *fts = searchName(p,base,field,"fts");
        if (!fts) return TCL_ERROR;
        Tcl_Obj *map = searchName(p,base,field,"keys");
        if (!map) return TCL_ERROR;
        /* Pick an inner alias distinct from the correlated outer name. */
        const char *keyAlias = sameQualifier(p,outer,TpStr(&p->c,"_tp_key")) ? "_tp_key2" : "_tp_key";
        const char *hitAlias = sameQualifier(p,outer,TpStr(&p->c,"_tp_hit")) ? "_tp_hit2" : "_tp_hit";
        if (score) {
            ADD("COALESCE((SELECT -"); ADD(hitAlias); ADD(".rank FROM ");
            TRY(objectName(p,schema,fts)); ADD("("); TRY(searchArgument(p,query));
            ADD(") AS "); ADD(hitAlias); ADD(" JOIN ");
            TRY(objectName(p,schema,map)); ADD(" AS "); ADD(keyAlias);
            ADD(" ON "); ADD(keyAlias); ADD(".docid = "); ADD(hitAlias); ADD(".rowid WHERE ");
            ADD(keyAlias); ADD(".source_rowid = "); TRY(qualifier(p,outer)); ADD("._rowid_), 0.0)");
        } else {
            ADD("("); TRY(qualifier(p,outer)); ADD("._rowid_ IN (SELECT source_rowid FROM ");
            TRY(objectName(p,schema,map)); ADD(" WHERE docid IN (SELECT rowid FROM ");
            TRY(objectName(p,schema,fts)); ADD("("); TRY(searchArgument(p,query)); ADD("))))");
        }
        return TCL_OK;
    }
    Tcl_Obj *column = searchName(p,base,field,"column");
    if (!column) return TCL_ERROR;
    if (!strcmp(p->dialect,"mysql")) {
        ADD(score ? "COALESCE(MATCH(" : "(MATCH(");
        TRY(qualifier(p,outer)); ADD("."); TRY(identifier(p,column)); ADD(") AGAINST (");
        TRY(searchArgument(p,query)); ADD(" IN NATURAL LANGUAGE MODE)");
        ADD(score ? ", 0.0)" : " > 0)");
    } else {
        ADD(score ? "COALESCE(pg_catalog.ts_rank(" : "(");
        TRY(qualifier(p,outer)); ADD("."); TRY(identifier(p,column));
        ADD(score ? ", " : " @@ ");
        ADD("pg_catalog.websearch_to_tsquery('pg_catalog.simple', ");
        TRY(searchArgument(p,query));
        ADD(score ? ")), 0.0)" : "))");
    }
    return TCL_OK;
}

static int exprBody(Compiler *p,Tcl_Obj *d,int flags) {
    Tcl_Obj *o=required(p,d,"node"); if(!o) return TCL_ERROR;
    const char *node=Tcl_GetString(o);
    if(!strcmp(node,"match") || !strcmp(node,"match_score")) return searchExpression(p,d,!strcmp(node,"match_score"));
    if(!strcmp(node,"col")) {
        TRY(keys(p,d,"node name table"));
        Tcl_Obj *name=required(p,d,"name"), *qual=TpGet(&p->c,d,"table");
        if(!name) return TCL_ERROR;
        if(qual) { TRY(qualifier(p,qual)); ADD("."); }
        return identifier(p,name);
    }
    if(!strcmp(node,"star")) {
        TRY(keys(p,d,"node table"));
        if(!(flags&STAR)) return TpError(&p->c,"VALIDATION","star is only valid in projections and count");
        o=TpGet(&p->c,d,"table"); if(o) { TRY(qualifier(p,o)); ADD("."); }
        ADD("*"); return TCL_OK;
    }
    if(!strcmp(node,"null")) { TRY(keys(p,d,"node")); ADD("NULL"); return TCL_OK; }
    if(!strcmp(node,"value") || !strcmp(node,"param")) {
        int named=!strcmp(node,"param");
        TRY(keys(p,d,named?"node name type":"node value type"));
        Tcl_Obj *value=required(p,d,named?"name":"value"), *type=required(p,d,"type");
        if(!value || !type) return TCL_ERROR;
        return bind(p,named?NULL:value,named?value:NULL,Tcl_GetString(type),1);
    }
    if (!strcmp(node, "scalar")) {
        TRY(keys(p,d,"node select"));
        if (p->writeTarget) return TpError(&p->c,"VALIDATION","scalar requires a SELECT expression");
        Tcl_Obj *query = required(p,d,"select");
        if (!query) return TCL_ERROR;
        ADD("(");
        TRY(selectSource(p,query,1,0));
        ADD(")");
        return TCL_OK;
    }
    if(!strcmp(node,"alias")) {
        TRY(keys(p,d,"node expr name"));
        if(!(flags&PROJECTION)) return TpError(&p->c,"VALIDATION","aliases are only valid in projections");
        Tcl_Obj *expr=required(p,d,"expr"), *name=required(p,d,"name");
        if(!expr || !name) return TCL_ERROR;
        if (Tcl_StringCaseMatch(Tcl_GetString(name),"__tpfts_*",1))
            return TpError(&p->c,"VALIDATION","reserved full-text projection alias");
        TRY(expression(p,expr,0)); ADD(" AS "); return identifier(p,name);
    }
    static const char *binary[]={"eq","=","ne","<>","lt","<","le","<=","gt",">","ge",">=","like","LIKE","add","+","sub","-","mul","*","div","/",NULL};
    for(int i=0;binary[i];i+=2) if(!strcmp(node,binary[i])) {
        TRY(keys(p,d,"node left right"));
        Tcl_Obj *l=required(p,d,"left"), *r=required(p,d,"right");
        if(!l || !r) return TCL_ERROR;
        ADD("("); TRY(expression(p,l,0)); ADD(" "); ADD(binary[i+1]); ADD(" ");
        TRY(expression(p,r,0)); ADD(")"); return TCL_OK;
    }
    if(!strcmp(node,"and") || !strcmp(node,"or") || !strcmp(node,"coalesce")) {
        TRY(keys(p,d,"node items"));
        o=required(p,d,"items"); if(!o) return TCL_ERROR;
        TpSize n; Tcl_Obj **v; TRY(Tcl_ListObjGetElements(p->c.interp,o,&n,&v));
        int coalesce=!strcmp(node,"coalesce");
        if(coalesce && n<2) return TpError(&p->c,"VALIDATION","COALESCE requires at least two expressions");
        if(!n) return TpError(&p->c,"VALIDATION","and/or require at least one expression");
        const char *separator=coalesce?", ":(!strcmp(node,"and")?" AND ":" OR ");
        ADD(coalesce?"COALESCE(":"(");
        for(TpSize i=0;i<n;i++) {
            if(i) ADD(separator);
            TRY(expression(p,v[i],0));
        }
        ADD(")"); return TCL_OK;
    }
    if(!strcmp(node,"in") || !strcmp(node,"not_in")) {
        TRY(keys(p,d,"node expr items"));
        Tcl_Obj *expr=required(p,d,"expr"); o=required(p,d,"items"); if(!o || !expr) return TCL_ERROR;
        TpSize n; Tcl_Obj **v; TRY(Tcl_ListObjGetElements(p->c.interp,o,&n,&v));
        /* Validate even an unused left expression, but do not leave unused binds. */
        if(!n) {
            Compiler check=*p; Tcl_DStringInit(&check.sql);
            check.params=TpDict(&p->c); check.types=TpDict(&p->c); check.named=TpDict(&p->c);
            check.required=TpList(&p->c); check.used=TpDict(&p->c); check.searchNamed=TpDict(&p->c);
            int code=expression(&check,expr,0); Tcl_DStringFree(&check.sql); TRY(code);
            ADD(!strcmp(node,"in")?"(1 = 0)":"(1 = 1)"); return TCL_OK;
        }
        ADD("("); TRY(expression(p,expr,0)); ADD(!strcmp(node,"in")?" IN (":" NOT IN (");
        for(TpSize i=0;i<n;i++) { if(i) ADD(", "); TRY(expression(p,v[i],0)); }
        ADD("))"); return TCL_OK;
    }
    const char *prefix=NULL,*suffix=NULL;
    int childFlags=0;
    if(!strcmp(node,"not")) { prefix="(NOT "; suffix=")"; }
    else if(!strcmp(node,"is_null")) { prefix="("; suffix=" IS NULL)"; }
    else if(!strcmp(node,"is_not_null")) { prefix="("; suffix=" IS NOT NULL)"; }
    else if(!strcmp(node,"asc") || !strcmp(node,"desc")) {
        if(!(flags&ORDERING)) return TpError(&p->c,"VALIDATION","asc/desc are only valid in order_by");
        prefix=""; suffix=!strcmp(node,"asc")?" ASC":" DESC";
    } else if(!strcmp(node,"count")) { prefix="COUNT("; suffix=")"; childFlags=STAR; }
    else if(!strcmp(node,"sum")) { prefix="SUM("; suffix=")"; }
    else if(!strcmp(node,"avg")) { prefix="AVG("; suffix=")"; }
    else if(!strcmp(node,"min")) { prefix="MIN("; suffix=")"; }
    else if(!strcmp(node,"max")) { prefix="MAX("; suffix=")"; }
    if(prefix) {
        TRY(keys(p,d,"node expr")); o=required(p,d,"expr"); if(!o) return TCL_ERROR;
        ADD(prefix); TRY(expression(p,o,childFlags)); ADD(suffix); return TCL_OK;
    }
    return TpError(&p->c,"VALIDATION","unknown expression node");
}

static int expression(Compiler *p,Tcl_Obj *d,int flags) {
    if(++p->depth>100) { --p->depth; return TpError(&p->c,"VALIDATION","expression nesting exceeds 100 levels"); }
    int code=exprBody(p,d,flags); --p->depth; return code;
}

/* Reuse compiler validation for parsed nodes, including context restrictions
 * and the tree depth bound. All temporary objects belong to the caller's arena. */
int TpCheckExpression(TpContext *c,Tcl_Obj *node,int flags) {
    Compiler p={0};
    p.c=*c; p.dialect="sqlite";
    p.params=TpDict(c); p.types=TpDict(c); p.bindings=TpDict(c); p.nullNames=TpDict(c);
    p.required=TpList(c); p.named=TpDict(c); p.used=TpDict(c); p.searchNamed=TpDict(c);
    Tcl_DStringInit(&p.sql);
    int code=expression(&p,node,flags);
    Tcl_DStringFree(&p.sql);
    return code;
}

static int clause(Compiler *p,Tcl_Obj *d,const char *key,const char *prefix,const char *separator,int flags,int mandatory) {
    Tcl_Obj *o=TpGet(&p->c,d,key);
    if(!o) return mandatory?TpError(&p->c,"VALIDATION","missing projection list"):TCL_OK;
    TpSize n; Tcl_Obj **v; TRY(Tcl_ListObjGetElements(p->c.interp,o,&n,&v));
    if(!n) return mandatory?TpError(&p->c,"VALIDATION","projection list cannot be empty"):TCL_OK;
    ADD(prefix);
    for(TpSize i=0;i<n;i++) { if(i) ADD(separator); TRY(expression(p,v[i],flags)); }
    return TCL_OK;
}

static int pagination(Compiler *p,Tcl_Obj *d) {
    Tcl_Obj *limit=TpGet(&p->c,d,"limit"), *offset=TpGet(&p->c,d,"offset");
    Tcl_Obj *values[]={limit,offset};
    for(int i=0;i<2;i++) if(values[i]) {
        Tcl_WideInt n; TRY(TpWideInt(&p->c,values[i],&n));
        if(n<0) return TpError(&p->c,"VALIDATION","limit and offset must be nonnegative");
    }
    if(limit) { ADD(" LIMIT "); TRY(bind(p,limit,NULL,"integer",0)); }
    else if(offset && !strcmp(p->dialect,"sqlite")) ADD(" LIMIT -1");
    else if(offset && !strcmp(p->dialect,"mysql")) ADD(" LIMIT 18446744073709551615");
    if(offset) { ADD(" OFFSET "); TRY(bind(p,offset,NULL,"integer",0)); }
    return TCL_OK;
}

static int simpleSelect(Compiler *p, Tcl_Obj *d, int ensureWhere, ProjectionWidth *width) {
    Tcl_Obj *source=TpGet(&p->c,d,"table");
    ADD("SELECT "); Tcl_Obj *distinct=TpGet(&p->c,d,"distinct");
    if(distinct) { int b; TRY(Tcl_GetBooleanFromObj(p->c.interp,distinct,&b)); if(b) ADD("DISTINCT "); }
    Tcl_Obj *columns=required(p,d,"columns");
    if (!columns) return TCL_ERROR;
    Tcl_Obj **items;
    TpSize count;
    TRY(Tcl_ListObjGetElements(p->c.interp,columns,&count,&items));
    if (!count) return TpError(&p->c,"VALIDATION","projection list cannot be empty");
    width->count=count;
    width->wildcard=0;
    for (TpSize i=0; i<count; i++) {
        if (i) ADD(", ");
        TRY(expression(p,items[i],PROJECTION | (source ? STAR : 0)));
        if (!strcmp(Tcl_GetString(TpGet(&p->c,items[i],"node")),"star")) {
            width->count=-1;
            width->wildcard=1;
        }
    }
    if (source) { ADD(" FROM "); TRY(table(p,source,READ_TABLE)); }
    Tcl_Obj *joins=TpGet(&p->c,d,"joins");
    if(joins) {
        TpSize n; Tcl_Obj **v; TRY(Tcl_ListObjGetElements(p->c.interp,joins,&n,&v));
        if (n && !source) return TpError(&p->c,"VALIDATION","JOIN requires a FROM table");
        for(TpSize i=0;i<n;i++) {
            TRY(keys(p,v[i],"type table on"));
            Tcl_Obj *t=required(p,v[i],"type"), *src=required(p,v[i],"table"), *on=required(p,v[i],"on");
            if(!t || !src || !on) return TCL_ERROR;
            if(!strcmp(Tcl_GetString(t),"inner")) ADD(" INNER JOIN ");
            else if(!strcmp(Tcl_GetString(t),"left")) ADD(" LEFT JOIN ");
            else return TpError(&p->c,"VALIDATION","unsupported join type");
            TRY(table(p,src,!strcmp(Tcl_GetString(t),"left") ? NULLABLE_TABLE : READ_TABLE)); ADD(" ON "); TRY(expression(p,on,0));
        }
    }
    /* SQLite needs a WHERE to distinguish UPSERT from a join condition. */
    if (ensureWhere) {
        Tcl_Obj *where = TpGet(&p->c,d,"where");
        TpSize count = 0;
        if (where) TRY(Tcl_ListObjLength(p->c.interp,where,&count));
        if (!count) ADD(" WHERE 1");
    }
    TRY(clause(p,d,"where"," WHERE "," AND ",0,0));
    TRY(clause(p,d,"group_by"," GROUP BY ",", ",0,0));
    TRY(clause(p,d,"having"," HAVING "," AND ",0,0));
    return TCL_OK;
}

/* SQLite does not accept a parenthesized SELECT as a union arm. A derived
 * table preserves a branch-local WITH, pagination, or right-side grouping. */
static int wrapUnionArm(Compiler *p, Tcl_Obj *query, int right) {
    return TpGet(&p->c,query,"with") || TpGet(&p->c,query,"order_by")
        || TpGet(&p->c,query,"limit") || TpGet(&p->c,query,"offset")
        || (right && TpGet(&p->c,query,"union"));
}

static int unionArm(Compiler *p, Tcl_Obj *query, int wrap, int ensureWhere, ProjectionWidth *width) {
    if (wrap) ADD("SELECT * FROM (");
    TRY(statement(p,query,ensureWhere && !wrap,width));
    if (wrap) {
        ADD(") AS "); TRY(identifier(p,TpStr(&p->c,"_tp_union")));
        if (ensureWhere) ADD(" WHERE 1");
    }
    return TCL_OK;
}

static int compoundSelect(Compiler *p,Tcl_Obj *operands,int ensureWhere,ProjectionWidth *width) {
    TRY(keys(p,operands,"left right all"));
    Tcl_Obj *left=required(p,operands,"left"), *right=required(p,operands,"right");
    Tcl_Obj *all=required(p,operands,"all");
    if (!left || !right || !all) return TCL_ERROR;
    int keep;
    TRY(Tcl_GetBooleanFromObj(p->c.interp,all,&keep));
    ProjectionWidth leftWidth,rightWidth;
    TRY(unionArm(p,left,wrapUnionArm(p,left,0),0,&leftWidth));
    ADD(keep ? " UNION ALL " : " UNION ");
    /* Only the right arm of the definition's top-level UNION may read the
     * definition itself. A derived table would hide that direct reference. */
    CteScope *owner=p->ctes;
    while (owner && owner->bodyDepth!=p->queryDepth) owner=owner->outer;
    int wrap=wrapUnionArm(p,right,1);
    if (owner && owner->recursive && !wrap)
        owner->selfDepth=p->queryDepth+1;
    int code=unionArm(p,right,wrap,ensureWhere,&rightWidth);
    if (owner) owner->selfDepth=0;
    TRY(code);
    if (leftWidth.count >= 0 && rightWidth.count >= 0 && leftWidth.count != rightWidth.count)
        return TpError(&p->c,"VALIDATION","UNION projection widths do not match");
    width->count=(leftWidth.count >= 0) ? leftWidth.count : rightWidth.count;
    width->wildcard=leftWidth.wildcard || rightWidth.wildcard;
    return TCL_OK;
}

static int cteDefinitions(Compiler *p, CteScope *scope, Tcl_Obj *definitions) {
    TpSize count;
    Tcl_Obj **items;
    TRY(Tcl_ListObjGetElements(p->c.interp,definitions,&count,&items));
    if (!count) return TpError(&p->c,"VALIDATION","WITH requires at least one definition");
    scope->names=TpDict(&p->c);
    for (TpSize i=0; i<count; i++) {
        TRY(keys(p,items[i],"name query columns"));
        Tcl_Obj *name=required(p,items[i],"name");
        if (!name) return TCL_ERROR;
        TRY(validIdentifier(p,name));
        /* Keep statement-local names distinct from generated physical FTS objects. */
        if (Tcl_StringCaseMatch(Tcl_GetString(name),"__tpfts_*",1))
            return TpError(&p->c,"VALIDATION","reserved full-text CTE name");
        if (strlen(Tcl_GetString(name)) > 63)
            return TpError(&p->c,"VALIDATION","CTE name exceeds 63 bytes");
        Tcl_Obj *key=cteKey(p,name), *previous=NULL;
        Tcl_DictObjGet(NULL,scope->names,key,&previous);
        if (previous) return TpError(&p->c,"VALIDATION","duplicate CTE name");
        Tcl_DictObjPut(NULL,scope->names,key,TpInt(&p->c,i));
    }
    ADD(scope->recursive ? "WITH RECURSIVE " : "WITH ");
    for (TpSize i=0; i<count; i++) {
        if (i) ADD(", ");
        TRY(identifier(p,TpGet(&p->c,items[i],"name")));
        Tcl_Obj *columns=TpGet(&p->c,items[i],"columns");
        TpSize declared=-1;
        if (columns) {
            Tcl_Obj **names;
            TRY(Tcl_ListObjGetElements(p->c.interp,columns,&declared,&names));
            if (!declared) return TpError(&p->c,"VALIDATION","empty CTE column list");
            Tcl_Obj *seen=TpDict(&p->c);
            ADD(" (");
            for (TpSize j=0; j<declared; j++) {
                Tcl_Obj *key=cteKey(p,names[j]), *previous=NULL;
                Tcl_DictObjGet(NULL,seen,key,&previous);
                if (previous) return TpError(&p->c,"VALIDATION","duplicate CTE column");
                Tcl_DictObjPut(NULL,seen,key,names[j]);
                if (j) ADD(", ");
                TRY(identifier(p,names[j]));
            }
            ADD(")");
        }
        Tcl_Obj *query=required(p,items[i],"query");
        if (!query) return TCL_ERROR;
        ADD(" AS (");
        ProjectionWidth width;
        scope->bodyDepth=p->queryDepth+1;
        scope->selfUsed=0;
        /* The defining SELECT cannot correlate to the FROM of its consumer. */
        QueryScope *consumer=p->scope;
        p->scope=NULL;
        int code=statement(p,query,0,&width);
        p->scope=consumer;
        TRY(code);
        if (declared >= 0 && width.count >= 0 && declared != width.count)
            return TpError(&p->c,"VALIDATION","CTE column list does not match projection width");
        ADD(")");
        scope->visible++;
    }
    scope->bodyDepth=0;
    ADD(" ");
    return TCL_OK;
}

static int selectStatement(Compiler *p,Tcl_Obj *d,int ensureWhere,ProjectionWidth *width) {
    Tcl_Obj *operands=TpGet(&p->c,d,"union"), *definitions=TpGet(&p->c,d,"with");
    TRY(keys(p,d,operands ? "version kind union with recursive order_by limit offset"
        : "version kind table columns where joins group_by having order_by limit offset distinct with recursive"));
    Tcl_Obj *recursive=TpGet(&p->c,d,"recursive");
    CteScope scope={0};
    if (recursive) {
        if (!definitions) return TpError(&p->c,"VALIDATION","recursive requires WITH");
        TRY(Tcl_GetBooleanFromObj(p->c.interp,recursive,&scope.recursive));
    }
    scope.outer=p->ctes;
    int code=TCL_OK;
    if (definitions) {
        p->ctes=&scope;
        code=cteDefinitions(p,&scope,definitions);
    }
    p->scope->ctes=p->ctes;
    if (code == TCL_OK) code=operands ? compoundSelect(p,operands,ensureWhere,width)
                                     : simpleSelect(p,d,ensureWhere,width);
    if (code == TCL_OK) code=clause(p,d,"order_by"," ORDER BY ",", ",ORDERING,0);
    if (code == TCL_OK) code=pagination(p,d);
    p->ctes=scope.outer;
    return code;
}

/* Use the first dictionary's order for every tuple, including statements
 * assembled directly as Tcl dictionaries without calling the builder. */
static int insertRows(Compiler *p, Tcl_Obj *rows) {
    TpSize count, width;
    Tcl_Obj **items;
    TRY(Tcl_ListObjGetElements(p->c.interp,rows,&count,&items));
    if (!count) return TpError(&p->c,"VALIDATION","empty insert row list");
    TRY(Tcl_DictObjSize(p->c.interp,items[0],&width));
    if (!width) return TpError(&p->c,"VALIDATION","empty insert row");
    Tcl_DictSearch search;
    Tcl_Obj *key, *val, *columns=TpList(&p->c);
    int done;
    TRY(Tcl_DictObjFirst(p->c.interp,items[0],&search,&key,&val,&done));
    while (!done) {
        Tcl_ListObjAppendElement(NULL,columns,key);
        Tcl_DictObjNext(&search,&key,&val,&done);
    }
    Tcl_DictObjDone(&search);
    Tcl_Obj **names;
    TRY(Tcl_ListObjGetElements(p->c.interp,columns,&width,&names));
    ADD(" (");
    for (TpSize j=0;j<width;j++) {
        if (j) ADD(", ");
        TRY(identifier(p,names[j]));
    }
    ADD(") VALUES ");
    for (TpSize i=0;i<count;i++) {
        TpSize n;
        TRY(Tcl_DictObjSize(p->c.interp,items[i],&n));
        if (n!=width) return TpError(&p->c,"VALIDATION","inconsistent insert row columns");
        if (i) ADD(", ");
        ADD("(");
        for (TpSize j=0;j<width;j++) {
            TRY(Tcl_DictObjGet(p->c.interp,items[i],names[j],&val));
            if (!val) return TpError(&p->c,"VALIDATION","missing insert row column");
            if (j) ADD(", ");
            TRY(expression(p,val,0));
        }
        ADD(")");
    }
    return TCL_OK;
}

static int statementBody(Compiler *p,Tcl_Obj *d,int ensureWhere,ProjectionWidth *width) {
    Tcl_Obj *version=required(p,d,"version"), *kind=required(p,d,"kind");
    if(!version || !kind) return TCL_ERROR;
    int ver; TRY(Tcl_GetIntFromObj(p->c.interp,version,&ver));
    if(ver!=1) return TpError(&p->c,"VALIDATION","unsupported statement version");
    const char *k=Tcl_GetString(kind);
    if(!strcmp(k,"select")) {
        ProjectionWidth ignored;
        return selectStatement(p,d,ensureWhere,width ? width : &ignored);
    }
    if (width) return TpError(&p->c,"VALIDATION","expected a SELECT statement");
    Tcl_Obj *source=required(p,d,"table");
    if (!source) return TCL_ERROR;
    int insert=!strcmp(k,"insert"), update=!strcmp(k,"update"), del=!strcmp(k,"delete");
    if(!insert && !update && !del) return TpError(&p->c,"VALIDATION","unknown statement kind");
    TRY(keys(p,d,insert?"version kind table values rows returning on_conflict insert_select":update?"version kind table values where returning":"version kind table where returning"));
    ADD(insert?"INSERT INTO ":update?"UPDATE ":"DELETE FROM "); TRY(table(p,source,WRITE_TABLE));
    p->writeTarget = TpGet(&p->c, source, "name");
    Tcl_Obj *from = TpGet(&p->c,d,"insert_select");
    Tcl_Obj *rows = TpGet(&p->c,d,"rows");
    if (rows) {
        if (from || TpGet(&p->c,d,"values"))
            return TpError(&p->c,"VALIDATION","rows conflicts with another insert source");
        TRY(insertRows(p,rows));
    } else if (from) {
        TRY(keys(p,from,"columns select"));
        if (TpGet(&p->c,d,"values")) return TpError(&p->c,"VALIDATION","insert_select conflicts with values");
        Tcl_Obj *columns = required(p,from,"columns"), *query = required(p,from,"select");
        if (!columns || !query) return TCL_ERROR;
        TpSize count;
        Tcl_Obj **items;
        TRY(Tcl_ListObjGetElements(p->c.interp,columns,&count,&items));
        if (!count) return TpError(&p->c,"VALIDATION","insert_select requires target columns");
        ADD(" (");
        for (TpSize i = 0; i < count; i++) {
            if (i) ADD(", ");
            TRY(identifier(p,items[i]));
        }
        ADD(") ");
        p->writeTarget = NULL;
        int upsert = !strcmp(p->dialect,"sqlite") && TpGet(&p->c,d,"on_conflict");
        TRY(selectSource(p,query,count,upsert));
        p->writeTarget = TpGet(&p->c,source,"name");
    } else if(!del) {
        Tcl_Obj *values=TpGet(&p->c,d,"values"); if(!values) values=TpDict(&p->c);
        TpSize n; TRY(Tcl_DictObjSize(p->c.interp,values,&n));
        if(!n) {
            if(update) return TpError(&p->c,"VALIDATION","update requires at least one assignment");
            ADD(!strcmp(p->dialect,"mysql")?" () VALUES ()":" DEFAULT VALUES");
        } else {
            Tcl_DictSearch search; Tcl_Obj *key,*val; int done,first=1,code=TCL_OK;
            ADD(insert?" (":" SET ");
            TRY(Tcl_DictObjFirst(p->c.interp,values,&search,&key,&val,&done));
            while(!done) {
                if(!first) ADD(", ");
                first=0;
                if((code=identifier(p,key))!=TCL_OK) break;
                if(update) { ADD(" = "); if((code=expression(p,val,0))!=TCL_OK) break; }
                Tcl_DictObjNext(&search,&key,&val,&done);
            }
            Tcl_DictObjDone(&search); TRY(code);
            if(insert) {
                ADD(") VALUES ("); first=1;
                TRY(Tcl_DictObjFirst(p->c.interp,values,&search,&key,&val,&done));
                while(!done) {
                    if(!first) ADD(", ");
                    first=0;
                    if((code=expression(p,val,0))!=TCL_OK) break;
                    Tcl_DictObjNext(&search,&key,&val,&done);
                }
                Tcl_DictObjDone(&search); TRY(code); ADD(")");
            }
        }
    }
    Tcl_Obj *conflict=TpGet(&p->c,d,"on_conflict");
    if(conflict) {
        if(!strcmp(p->dialect,"mysql")) return TpError(&p->c,"UNSUPPORTED","ON CONFLICT is not supported by the mysql dialect");
        TRY(keys(p,conflict,"columns values"));
        Tcl_Obj *columns=TpGet(&p->c,conflict,"columns"), *values=TpGet(&p->c,conflict,"values");
        if(!columns || !values) return TpError(&p->c,"VALIDATION","on_conflict requires columns and values");
        TpSize n; Tcl_Obj **items;
        TRY(Tcl_ListObjGetElements(p->c.interp,columns,&n,&items));
        if(!n) return TpError(&p->c,"VALIDATION","on_conflict requires at least one target column");
        ADD(" ON CONFLICT (");
        for(TpSize i=0;i<n;i++) { if(i) ADD(", "); TRY(identifier(p,items[i])); }
        ADD(") DO ");
        TRY(Tcl_DictObjSize(p->c.interp,values,&n));
        if(!n) { ADD("NOTHING"); } else {
            ADD("UPDATE SET ");
            p->conflictUpdate = 1;
            Tcl_DictSearch search; Tcl_Obj *key,*val; int done,first=1,code=TCL_OK;
            TRY(Tcl_DictObjFirst(p->c.interp,values,&search,&key,&val,&done));
            while(!done) {
                if(!first) ADD(", ");
                first=0;
                if((code=identifier(p,key))!=TCL_OK) break;
                ADD(" = ");
                if((code=expression(p,val,0))!=TCL_OK) break;
                Tcl_DictObjNext(&search,&key,&val,&done);
            }
            Tcl_DictObjDone(&search); TRY(code);
        }
    }
    p->conflictUpdate = 0;
    if(!insert) TRY(clause(p,d,"where"," WHERE "," AND ",0,0));
    Tcl_Obj *ret=TpGet(&p->c,d,"returning");
    if(ret) {
        TpSize n; TRY(Tcl_ListObjLength(p->c.interp,ret,&n));
        if(n && !strcmp(p->dialect,"mysql")) return TpError(&p->c,"UNSUPPORTED","RETURNING is not supported by the mysql dialect");
    }
    return clause(p,d,"returning"," RETURNING ",", ",PROJECTION|STAR,0);
}

static int statement(Compiler *p,Tcl_Obj *d,int ensureWhere,ProjectionWidth *width) {
    if (p->queryDepth >= 100) return TpError(&p->c,"VALIDATION","query nesting exceeds 100 levels");
    p->queryDepth++;
    QueryScope scope = {d, p->ctes, p->scope};
    p->scope = &scope;
    int code = statementBody(p,d,ensureWhere,width);
    p->queryDepth--;
    p->scope = scope.outer;
    return code;
}

int TpCompileCmd(ClientData unused,Tcl_Interp *interp,int objc,Tcl_Obj *const objv[]) {
    (void)unused;
    if(objc<2 || objc%2!=0) { Tcl_WrongNumArgs(interp,1,objv,"statement ?-dialect sqlite|postgresql|mysql? ?-params dict? ?-nulls names? ?-prefix name?"); return TCL_ERROR; }
    Compiler p={0}; p.c.interp=interp; p.c.arena=Tcl_NewListObj(0,NULL); Tcl_IncrRefCount(p.c.arena);
    Tcl_DStringInit(&p.sql); p.dialect="sqlite";
    p.params=TpDict(&p.c); p.types=TpDict(&p.c); p.bindings=TpDict(&p.c); p.nullNames=TpDict(&p.c);
    p.required=TpList(&p.c); p.named=TpDict(&p.c); p.used=TpDict(&p.c); p.searchNamed=TpDict(&p.c);
    int code=TCL_ERROR;
    for(int i=2;i<objc;i+=2) {
        const char *opt=Tcl_GetString(objv[i]);
        if(!strcmp(opt,"-dialect")) p.dialect=Tcl_GetString(objv[i+1]);
        else if(!strcmp(opt,"-prefix")) {
            if(checkPrefix(&p.c,objv[i+1]) != TCL_OK) goto done;
            p.prefix = Tcl_GetCharLength(objv[i+1]) ? objv[i+1] : NULL;
        } else if(!strcmp(opt,"-params")) {
            TpSize n; if(Tcl_DictObjSize(interp,objv[i+1],&n)!=TCL_OK) goto done;
            p.bindings=objv[i+1];
        } else if(!strcmp(opt,"-nulls")) {
            TpSize n; Tcl_Obj **v;
            if(Tcl_ListObjGetElements(interp,objv[i+1],&n,&v)!=TCL_OK) goto done;
            for(TpSize j=0;j<n;j++) Tcl_DictObjPut(NULL,p.nullNames,v[j],TpInt(&p.c,1));
        } else { TpError(&p.c,"ARGS","unknown compile option"); goto done; }
    }
    if(strcmp(p.dialect,"sqlite") && strcmp(p.dialect,"postgresql") && strcmp(p.dialect,"mysql")) {
        TpError(&p.c,"DIALECT","dialect must be sqlite, postgresql, or mysql"); goto done;
    }
    if(statement(&p,objv[1],0,NULL)!=TCL_OK) goto done;
    /* Catch misspelled bindings; explicit NULL must not also have a value. */
    Tcl_Obj *sets[]={p.bindings,p.nullNames};
    for(int i=0;i<2;i++) {
        Tcl_DictSearch search; Tcl_Obj *key,*val,*found; int end;
        Tcl_DictObjFirst(NULL,sets[i],&search,&key,&val,&end);
        while(!end) {
            Tcl_DictObjGet(NULL,p.used,key,&found);
            if(!found) { Tcl_DictObjDone(&search); TpError(&p.c,"PARAMETER","provided parameter is not used by the statement"); goto done; }
            if(i==1) {
                Tcl_DictObjGet(NULL,p.bindings,key,&found);
                if(found) { Tcl_DictObjDone(&search); TpError(&p.c,"PARAMETER","parameter cannot have both a value and NULL"); goto done; }
            }
            Tcl_DictObjNext(&search,&key,&val,&end);
        }
        Tcl_DictObjDone(&search);
    }
    Tcl_Obj *result=TpDict(&p.c);
    TpPut(&p.c,result,"sql",TpOwn(&p.c,Tcl_NewStringObj(Tcl_DStringValue(&p.sql),Tcl_DStringLength(&p.sql))));
    TpPut(&p.c,result,"params",p.params); TpPut(&p.c,result,"types",p.types);
    TpPut(&p.c,result,"required",p.required); TpPut(&p.c,result,"dialect",TpStr(&p.c,p.dialect));
    Tcl_SetObjResult(interp,result); code=TCL_OK;
done:
    Tcl_DStringFree(&p.sql); Tcl_DecrRefCount(p.c.arena); return code;
}
