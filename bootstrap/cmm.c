#if !defined(_WIN32)
#  define _XOPEN_SOURCE 700
#  define _DEFAULT_SOURCE 1
#endif
/* cmm — a self-contained native compiler for the cmm language.
 *
 * This is a C port of the original Python frontend (lexer, parser, analyzer,
 * code generator and driver). It depends only on a C compiler at runtime
 * (which the toolchain already requires to link programs), so the toolchain
 * ships as a single native binary with no interpreter dependency.
 *
 * Pipeline:  .cmm source -> tokens -> AST -> analyzed AST -> C99 -> native.
 *
 * The cmm runtime (cmm_runtime.c / .h) is embedded in this binary (see
 * embedded_runtime.h) and written to a temporary directory at build time, so
 * no separate runtime files need to be distributed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <ctype.h>

#include "embedded_runtime.h"

#ifdef _WIN32
  #define PATHSEP '\\'
  #define NULLDEV "NUL"
  #define EXESUF  ".exe"
#else
  #define PATHSEP '/'
  #define NULLDEV "/dev/null"
  #define EXESUF  ""
#endif

#define CMMC_VERSION "0.8.0"

/* ===================================================================== */
/* Allocation + small utilities                                          */
/* ===================================================================== */
static void *xmalloc(size_t n){ void *p=malloc(n?n:1); if(!p){fprintf(stderr,"cmm: out of memory\n");exit(1);} return p; }
static void *xrealloc(void *q,size_t n){ void *p=realloc(q,n?n:1); if(!p){fprintf(stderr,"cmm: out of memory\n");exit(1);} return p; }
static char *xstrdup(const char *s){ size_t n=strlen(s)+1; char *p=(char*)xmalloc(n); memcpy(p,s,n); return p; }
static char *xstrndup(const char *s,size_t n){ char *p=(char*)xmalloc(n+1); memcpy(p,s,n); p[n]=0; return p; }

/* printf into a freshly allocated string */
static char *sfmt(const char *fmt, ...){
    va_list ap; va_start(ap,fmt);
    va_list ap2; va_copy(ap2,ap);
    int n=vsnprintf(NULL,0,fmt,ap); va_end(ap);
    char *buf=(char*)xmalloc((size_t)n+1);
    vsnprintf(buf,(size_t)n+1,fmt,ap2); va_end(ap2);
    return buf;
}

/* growable pointer vector */
typedef struct { void **data; int len, cap; } Vec;
static void vec_push(Vec *v, void *p){
    if(v->len==v->cap){ v->cap=v->cap?v->cap*2:8; v->data=(void**)xrealloc(v->data,(size_t)v->cap*sizeof(void*)); }
    v->data[v->len++]=p;
}

/* growable text buffer */
typedef struct { char *p; size_t len, cap; } Buf;
static void buf_addn(Buf *b, const char *s, size_t n){
    if(b->len+n+1>b->cap){ while(b->len+n+1>b->cap) b->cap=b->cap?b->cap*2:256; b->p=(char*)xrealloc(b->p,b->cap); }
    memcpy(b->p+b->len,s,n); b->len+=n; b->p[b->len]=0;
}
static void buf_add(Buf *b, const char *s){ buf_addn(b,s,strlen(s)); }
static void buf_addf(Buf *b, const char *fmt, ...){
    va_list ap; va_start(ap,fmt); va_list ap2; va_copy(ap2,ap);
    int n=vsnprintf(NULL,0,fmt,ap); va_end(ap);
    char *t=(char*)xmalloc((size_t)n+1); vsnprintf(t,(size_t)n+1,fmt,ap2); va_end(ap2);
    buf_addn(b,t,(size_t)n); free(t);
}

static int set_has(const char *const *arr, int n, const char *s){
    for(int i=0;i<n;i++) if(strcmp(arr[i],s)==0) return 1;
    return 0;
}

/* indentation string of 4*ind spaces (freshly allocated) */
static char *pads(int ind){
    int n=ind*4; char *s=(char*)xmalloc((size_t)n+1);
    memset(s,' ',(size_t)n); s[n]=0; return s;
}

/* ===================================================================== */
/* Diagnostics                                                           */
/* ===================================================================== */
static void die_at(const char *file,int line,int col,const char *fmt,...){
    va_list ap; va_start(ap,fmt);
    fprintf(stderr,"%s:%d:%d: error: ",file?file:"<input>",line,col);
    vfprintf(stderr,fmt,ap); fputc('\n',stderr); va_end(ap);
    exit(1);
}
static void die(const char *fmt,...){
    va_list ap; va_start(ap,fmt);
    fprintf(stderr,"error: "); vfprintf(stderr,fmt,ap); fputc('\n',stderr); va_end(ap);
    exit(1);
}

/* ===================================================================== */
/* Type model                                                            */
/* ===================================================================== */
typedef struct Type { const char *name; struct Type **args; int nargs; int nullable; } Type;

static Type *type_new(const char *name, Type **args, int nargs){
    Type *t=(Type*)xmalloc(sizeof(Type));
    t->name=name; t->nargs=nargs; t->nullable=0;
    if(nargs){ t->args=(Type**)xmalloc(sizeof(Type*)*(size_t)nargs); for(int i=0;i<nargs;i++) t->args[i]=args[i]; }
    else t->args=NULL;
    return t;
}
static Type *type0(const char *name){ return type_new(name,NULL,0); }

/* T? -- "may be absent". Never mutate a shared singleton in place (that
 * would nullify every other use of the bare type); always copy. */
static Type *type_opt(Type *t){ Type *r=type_new(t->name,t->args,t->nargs); r->nullable=1; return r; }
static Type *type_bare(Type *t){ if(!t->nullable) return t; Type *r=type_new(t->name,t->args,t->nargs); r->nullable=0; return r; }

static Type *T_INT, *T_FLOAT, *T_BOOL, *T_STRING, *T_DATA, *T_VOID, *T_SOCKET;
static Type *T_ELEM, *T_VAL, *T_VAL_OPT;   /* sentinels for generic value-method returns */
static Type *T_INT_OPT, *T_FLOAT_OPT, *T_STRING_OPT, *T_DATA_OPT;   /* stdlib nullable singletons */

static Type *list_of(Type *t){ Type *a[1]={t}; return type_new("List",a,1); }
static Type *dict_of(Type *k, Type *v){ Type *a[2]={k,v}; return type_new("Dict",a,2); }
static Type *job_of(Type *t){ Type *a[1]={t}; return type_new("Job",a,1); }
static Type *namespace_of(const char *n){ Type *a[1]={type0(n)}; return type_new("Namespace",a,1); }

static int type_eq(Type *a, Type *b){
    if(a==b) return 1;
    if(!a||!b) return 0;
    if(strcmp(a->name,b->name)!=0) return 0;
    if(a->nullable!=b->nullable) return 0;
    if(a->nargs!=b->nargs) return 0;
    for(int i=0;i<a->nargs;i++) if(!type_eq(a->args[i],b->args[i])) return 0;
    return 1;
}
static int type_is_numeric(Type *t){ return strcmp(t->name,"Int")==0 || strcmp(t->name,"Float")==0; }

static const char *PRIMS[] = {"Int","Float","Bool","String","Data"};
static const char *NATIVE_NS[] = {"Console","Math","File","Date","Json","Socket","Http","Sys","Lambda","Zip","Crypto","Base64","Mysql","Preg","Serve","Cert"};
static const char *NATIVE_CLS[] = {"String","Int","Float","Bool","List","Dict","Data","Json",
                                   "File","Socket","Console","Date","Math","Job","Http","Sys","Lambda","Zip","Crypto","Base64","Mysql","Preg","Serve","Cert"};
static int is_native_ns(const char *s){ return set_has(NATIVE_NS,(int)(sizeof NATIVE_NS/sizeof*NATIVE_NS),s); }
static int is_native_cls(const char *s){ return set_has(NATIVE_CLS,(int)(sizeof NATIVE_CLS/sizeof*NATIVE_CLS),s); }

/* ---- namespace method table: (ns, method) -> cfn, ret, arity(-1=any) ---- */
typedef struct { const char *ns, *method, *cfn; Type **ret; int arity; } NSMethod;
/* ret stored as Type** (pointer to the global slot) so the singletons are
 * initialised before use at runtime. */
static NSMethod *NSM;     /* filled by init_tables */
static int NSM_N;
typedef struct { const char *base, *method, *cfn; Type **ret; int arity; } VMethod;
static VMethod *VM;
static int VM_N;

/* storage for ret slots */
static Type *RT_list_str;   /* List[String] */
static Type *RT_list_data;  /* List[Data] */

static void init_tables(void){
    T_INT=type0("Int"); T_FLOAT=type0("Float"); T_BOOL=type0("Bool");
    T_STRING=type0("String"); T_DATA=type0("Data"); T_VOID=type0("Void");
    T_SOCKET=type0("Socket");
    T_ELEM=type0("_elem"); T_VAL=type0("_val"); T_VAL_OPT=type0("_val_opt");
    T_INT_OPT=type_opt(T_INT); T_FLOAT_OPT=type_opt(T_FLOAT);
    T_STRING_OPT=type_opt(T_STRING); T_DATA_OPT=type_opt(T_DATA);
    RT_list_str=list_of(T_STRING);
    RT_list_data=list_of(T_DATA);

    static NSMethod nsm[] = {
        {"Console","print","cmm_console_print",&T_VOID,-1},
        {"Console","println","cmm_console_println",&T_VOID,-1},
        {"Console","read","cmm_console_read",&T_STRING,0},
        {"Math","sqrt","cmm_math_sqrt",&T_FLOAT,1},
        {"Math","abs","cmm_math_abs",&T_FLOAT,1},
        {"Math","pow","cmm_math_pow",&T_FLOAT,2},
        {"Math","floor","cmm_math_floor",&T_INT,1},
        {"Math","ceil","cmm_math_ceil",&T_INT,1},
        {"Math","min","cmm_math_min",&T_FLOAT,2},
        {"Math","max","cmm_math_max",&T_FLOAT,2},
        {"Math","random","cmm_math_random",&T_FLOAT,0},
        {"Math","pi","cmm_math_pi",&T_FLOAT,0},
        {"File","read","cmm_file_read",&T_STRING,1},
        {"File","write","cmm_file_write",&T_BOOL,2},
        {"File","append","cmm_file_append",&T_BOOL,2},
        {"File","exists","cmm_file_exists",&T_BOOL,1},
        {"File","delete","cmm_file_delete",&T_BOOL,1},
        {"Date","now","cmm_date_now",&T_INT,0},
        {"Date","format","cmm_date_format",&T_STRING,2},
        {"Date","amzDate","cmm_date_amz",&T_STRING,0},
        {"Date","date","cmm_date_date",&T_STRING,2},
        {"Date","gmdate","cmm_date_gmdate",&T_STRING,2},
        {"Json","encode","cmm_json_encode",&T_STRING,1},
        {"Json","decode","cmm_json_decode",&T_DATA,1},
        {"Json","pretty","cmm_json_pretty",&T_STRING,1},
        {"Json","parse","cmm_json_decode",&T_DATA,1},
        {"Json","stringify","cmm_json_encode",&T_STRING,1},
        {"Socket","connect","cmm_socket_connect",&T_SOCKET,2},
        {"Socket","listen","cmm_socket_listen",&T_SOCKET,1},
        {"Socket","listenAny","cmm_socket_listen_any",&T_SOCKET,1},
        {"Http","get","cmm_http_get",&T_STRING_OPT,1},
        {"Http","post","cmm_http_post",&T_STRING_OPT,2},
        {"Http","request","cmm_http_request",&T_STRING_OPT,4},
        {"Sys","exit","cmm_sys_exit",&T_VOID,1},
        {"Sys","exec","cmm_sys_run",&T_STRING,1},
        {"Sys","shell","cmm_sys_shell",&T_INT,1},
        {"Sys","env","cmm_sys_env",&T_STRING,1},
        {"Sys","args","cmm_sys_args",&RT_list_str,0},
        {"Sys","cwd","cmm_sys_cwd",&T_STRING,0},
        {"Sys","chdir","cmm_sys_chdir",&T_BOOL,1},
        {"Sys","sleep","cmm_sys_sleep",&T_VOID,1},
        {"Sys","peakRss","cmm_sys_peak_rss",&T_INT,0},
        {"Lambda","next","cmm_lambda_next",&T_STRING,0},
        {"Lambda","success","cmm_lambda_success",&T_BOOL,1},
        {"Lambda","failure","cmm_lambda_failure",&T_BOOL,2},
        {"Lambda","initError","cmm_lambda_init_error",&T_BOOL,2},
        {"Lambda","requestId","cmm_lambda_request_id",&T_STRING,0},
        {"Lambda","deadlineMs","cmm_lambda_deadline",&T_INT,0},
        {"Lambda","invokedArn","cmm_lambda_arn",&T_STRING,0},
        {"Lambda","traceId","cmm_lambda_trace",&T_STRING,0},
        {"Lambda","log","cmm_lambda_log",&T_VOID,1},
        {"Zip","build","cmm_zip_build",&T_STRING,1},
        {"Zip","unzip","cmm_zip_unzip",&T_INT,2},
        {"Http","send","cmm_http_send",&T_DATA,4},
        {"Crypto","sha256Hex","cmm_crypto_sha256hex",&T_STRING,1},
        {"Crypto","sha256Raw","cmm_crypto_sha256_raw",&T_STRING,1},
        {"Crypto","sha1Hex","cmm_crypto_sha1hex",&T_STRING,1},
        {"Crypto","hmacSha256","cmm_crypto_hmac_sha256",&T_STRING,2},
        {"Crypto","hmacSha256Hex","cmm_crypto_hmac_sha256_hex",&T_STRING,2},
        {"Crypto","hmacSha1","cmm_crypto_hmac_sha1",&T_STRING,2},
        {"Crypto","hotp","cmm_crypto_hotp",&T_STRING,3},
        {"Crypto","timingSafeEqual","cmm_crypto_timing_safe_equal",&T_BOOL,2},
        {"Crypto","hex","cmm_crypto_hex",&T_STRING,1},
        {"Crypto","randomHex","cmm_crypto_random_hex",&T_STRING,1},
        {"Base64","encode","cmm_base64_encode",&T_STRING,1},
        {"Base64","decode","cmm_base64_decode",&T_STRING,1},
        {"Base64","encodeUrl","cmm_base64_encode_url",&T_STRING,1},
        {"Cert","genKeyEc","cmm_cert_gen_key_ec",&T_STRING,0},
        {"Cert","pubJwk","cmm_cert_pub_jwk",&T_DATA,1},
        {"Cert","jwsSignEs256","cmm_cert_jws_sign_es256",&T_STRING,2},
        {"Cert","csrDer","cmm_cert_csr_der",&T_STRING,2},
        {"Mysql","connect","cmm_mysql_connect",&T_INT_OPT,5},
        {"Mysql","connectTls","cmm_mysql_connect_tls",&T_INT_OPT,6},
        {"Mysql","query","cmm_mysql_query",&RT_list_data,2},
        {"Mysql","exec","cmm_mysql_exec",&T_INT,2},
        {"Mysql","insertId","cmm_mysql_insert_id",&T_INT,1},
        {"Mysql","affected","cmm_mysql_affected",&T_INT,1},
        {"Mysql","error","cmm_mysql_error",&T_STRING,1},
        {"Mysql","close","cmm_mysql_close",&T_BOOL,1},
        {"Http","parseRequest","cmm_req_parse",&T_DATA,1},
        {"Serve","listen","cmm_serve_listen",&T_BOOL,1},
        {"Serve","listenAny","cmm_serve_listen_any",&T_BOOL,1},
        {"Serve","listenTls","cmm_serve_listen_tls",&T_BOOL,3},
        {"Serve","next","cmm_serve_next",&T_STRING,0},
        {"Serve","respond","cmm_serve_respond",&T_BOOL,1},
        {"Preg","match","cmm_preg_match",&RT_list_str,2},
        {"Preg","test","cmm_preg_test",&T_BOOL,2},
        {"Preg","matchAll","cmm_preg_match_all",&RT_list_str,2},
        {"Preg","replace","cmm_preg_replace",&T_STRING,3},
        {"Preg","split","cmm_preg_split",&RT_list_str,2},
        {"Preg","quote","cmm_preg_quote",&T_STRING,1},
        {"Sys","os","cmm_sys_os",&T_STRING,0},
        {"Sys","arch","cmm_sys_arch",&T_STRING,0},
        {"Sys","platform","cmm_sys_platform",&T_STRING,0},
        {"Lambda","create","cmm_lambda_create",&T_STRING,3},
        {"Lambda","updateCode","cmm_lambda_update_code",&T_STRING,2},
    };
    NSM=nsm; NSM_N=(int)(sizeof nsm/sizeof*nsm);

    static VMethod vm[] = {
        {"String","length","cmm_string_length",&T_INT,0},
        {"String","substring","cmm_string_substring",&T_STRING,2},
        {"String","indexOf","cmm_string_indexof",&T_INT,1},
        {"String","contains","cmm_string_contains",&T_BOOL,1},
        {"String","startsWith","cmm_string_startswith",&T_BOOL,1},
        {"String","endsWith","cmm_string_endswith",&T_BOOL,1},
        {"String","upper","cmm_string_upper",&T_STRING,0},
        {"String","lower","cmm_string_lower",&T_STRING,0},
        {"String","trim","cmm_string_trim",&T_STRING,0},
        {"String","split","cmm_string_split",&RT_list_str,1},
        {"String","replace","cmm_string_replace",&T_STRING,2},
        {"String","toInt","cmm_string_toint",&T_INT_OPT,0},
        {"String","toFloat","cmm_string_tofloat",&T_FLOAT_OPT,0},
        {"String","toStr","cmm_identity",&T_STRING,0},
        {"List","add","cmm_list_add",&T_VOID,1},
        {"List","remove","cmm_list_remove",&T_VOID,1},
        /* Indexing is an assertion, not a query: out-of-range traps
           (cmm_panic), it never returns the absent value. */
        {"List","get","cmm_list_get_checked",&T_ELEM,1},
        {"List","set","cmm_list_set",&T_VOID,2},
        {"List","length","cmm_list_length",&T_INT,0},
        {"List","contains","cmm_list_contains",&T_BOOL,1},
        {"List","clear","cmm_list_clear",&T_VOID,0},
        {"Dict","get","cmm_dict_get",&T_VAL,1},
        {"Dict","find","cmm_dict_get",&T_VAL_OPT,1},   /* same lookup, T? for a genuine "may be missing" query */
        {"Dict","set","cmm_dict_set",&T_VOID,2},
        {"Dict","has","cmm_dict_has",&T_BOOL,1},
        {"Dict","remove","cmm_dict_remove",&T_VOID,1},
        {"Dict","keys","cmm_dict_keys",&RT_list_str,0},
        {"Dict","length","cmm_dict_length",&T_INT,0},
        {"Data","get","cmm_data_get",&T_DATA,1},
        {"Data","find","cmm_data_get",&T_DATA_OPT,1},   /* same lookup, T? for a genuine "may be missing" query */
        {"Data","set","cmm_data_set",&T_VOID,2},
        {"Data","has","cmm_data_has",&T_BOOL,1},
        {"Data","length","cmm_data_length",&T_INT,0},
        {"Data","keys","cmm_data_keys",&RT_list_str,0},
        {"Data","type","cmm_data_type",&T_STRING,0},
        {"Data","at","cmm_data_at",&T_DATA,1},
        {"Data","path","cmm_data_path",&T_DATA,1},
        {"Data","getStr","cmm_data_get_str",&T_STRING,1},
        {"Data","getInt","cmm_data_get_int",&T_INT,1},
        {"Data","getFloat","cmm_data_get_float",&T_FLOAT,1},
        {"Data","getBool","cmm_data_get_bool",&T_BOOL,1},
        {"Data","isObject","cmm_data_is_object",&T_BOOL,0},
        {"Data","isArray","cmm_data_is_array",&T_BOOL,0},
        {"Data","isNull","cmm_data_is_null",&T_BOOL,0},
        {"Data","add","cmm_list_add",&T_VOID,1},
        {"Int","toStr","cmm_int_tostr",&T_STRING,0},
        {"Int","toFloat","cmm_int_tofloat",&T_FLOAT,0},
        {"Float","toStr","cmm_float_tostr",&T_STRING,0},
        {"Float","toInt","cmm_float_toint",&T_INT,0},
        {"Bool","toStr","cmm_bool_tostr",&T_STRING,0},
        {"Socket","write","cmm_socket_write",&T_BOOL,1},
        {"Socket","read","cmm_socket_read",&T_STRING,1},
        {"Socket","readAll","cmm_socket_readall",&T_STRING,0},
        {"Socket","close","cmm_socket_close",&T_BOOL,0},
        {"Socket","accept","cmm_socket_accept",&T_SOCKET,0},
    };
    VM=vm; VM_N=(int)(sizeof vm/sizeof*vm);
}

static NSMethod *ns_lookup(const char *ns, const char *m){
    for(int i=0;i<NSM_N;i++) if(strcmp(NSM[i].ns,ns)==0 && strcmp(NSM[i].method,m)==0) return &NSM[i];
    return NULL;
}
static VMethod *vm_lookup(const char *base, const char *m){
    for(int i=0;i<VM_N;i++) if(strcmp(VM[i].base,base)==0 && strcmp(VM[i].method,m)==0) return &VM[i];
    return NULL;
}
static int vm_base_known(const char *base){
    for(int i=0;i<VM_N;i++) if(strcmp(VM[i].base,base)==0) return 1;
    return 0;
}

/* ===================================================================== */
/* AST                                                                   */
/* ===================================================================== */
typedef struct TypeRef { const char *name; struct TypeRef **args; int nargs; int line, col; int nullable; } TypeRef;

enum {
    /* statements */
    N_ASSIGN, N_EMPTYDECL, N_INCDEC, N_EXPRSTMT, N_RETURN, N_IF, N_WHILE,
    N_FOR, N_USELOCK, N_LETELSE,
    /* expressions */
    N_INT, N_FLOAT, N_STRING, N_BOOL, N_LISTLIT, N_DICTLIT, N_NAME,
    N_CLASSVARREF, N_BINARY, N_UNARY, N_EMPTYCHECK, N_INDEX, N_CALL,
    N_MEMBER, N_RUN, N_WAIT
};

typedef struct Node {
    int kind, line, col;
    Type *type;                 /* inferred by analyzer */
    /* scalars / literals */
    long long ival; double fval; const char *sval; int bval;
    const char *name;           /* Name/ClassVarRef/Member/For-var/EmptyDecl */
    const char *op;             /* Binary/Unary/IncDec operator */
    TypeRef *tref;              /* EmptyDecl type */
    /* generic children */
    struct Node *a, *b;         /* see per-kind notes */
    /* sequences */
    struct Node **items; int nitems;    /* ListLit items / Call args / DictLit keys */
    struct Node **items2; int nitems2;  /* DictLit values */
    struct Node **body;  int nbody;     /* While/For/UseLock body, If-then */
    struct Node **els;   int nels; int has_else;  /* If else */
    const char **svars;  int nsvars;    /* UseLock class-var names */
    int declares;                       /* Assign first-assignment */
    Type *elem_type;                    /* For */
    /* call resolution */
    struct Node *callee;
    const char *call_kind, *target_class, *method;
} Node;

typedef struct { const char *name; TypeRef *type; int line, col; } Param;
typedef struct { const char *name; TypeRef *type; int line, col; } ClassVar;
typedef struct { const char *name; const char *url; const char *path; int line, col; } Use;
typedef struct {
    const char *name; Param **params; int nparams;
    TypeRef *ret; Node **body; int nbody; int is_native; int line, col;
} Function;
typedef struct {
    const char *classname; int is_native;
    Use **uses; int nuses;
    ClassVar **vars; int nvars;
    Function **funcs; int nfuncs;
    int line, col;
} Module;

static Node *node_new(int kind,int line,int col){
    Node *n=(Node*)xmalloc(sizeof(Node)); memset(n,0,sizeof(Node));
    n->kind=kind; n->line=line; n->col=col; return n;
}

static Type *type_from_ref(TypeRef *r){
    Type **args=NULL;
    if(r->nargs){ args=(Type**)xmalloc(sizeof(Type*)*(size_t)r->nargs);
        for(int i=0;i<r->nargs;i++) args[i]=type_from_ref(r->args[i]); }
    Type *t=type_new(r->name,args,r->nargs);
    t->nullable=r->nullable;
    return t;
}

/* module helpers */
static int mod_var_index(Module *m, const char *name){
    for(int i=0;i<m->nvars;i++) if(strcmp(m->vars[i]->name,name)==0) return i;
    return -1;
}
static ClassVar *mod_var(Module *m, const char *name){
    for(int i=0;i<m->nvars;i++) if(strcmp(m->vars[i]->name,name)==0) return m->vars[i];
    return NULL;
}
static Function *mod_func(Module *m, const char *name){
    for(int i=0;i<m->nfuncs;i++) if(strcmp(m->funcs[i]->name,name)==0) return m->funcs[i];
    return NULL;
}
static Type *func_ret_type(Function *f){ return f->ret ? type_from_ref(f->ret) : T_VOID; }

/* ===================================================================== */
/* Lexer                                                                 */
/* ===================================================================== */
static const char *KEYWORDS[] = {
    "class","use","fn","if","else","for","in","while","return","run","wait",
    "empty","native","let","and","or","not","true","false"
};
/* multi-char operators, longest first */
static const char *OPERATORS[] = {
    "->","==","!=","<=",">=","++","--",
    "+","-","*","/","%","=","<",">",
    "{","}","(",")","[","]",
    ";",":",",",".","@","?"
};

typedef struct { const char *kind; const char *value; int line, col; } Token;

typedef struct {
    const char *src; size_t n; const char *file;
    size_t i; int line, col;
    Vec toks;
} Lexer;

static char lx_peek(Lexer *L, size_t off){ size_t j=L->i+off; return j<L->n ? L->src[j] : 0; }
static char lx_adv(Lexer *L){ char c=L->src[L->i++]; if(c=='\n'){L->line++;L->col=1;} else L->col++; return c; }
static void lx_add(Lexer *L,const char *kind,const char *val,int line,int col){
    Token *t=(Token*)xmalloc(sizeof(Token)); t->kind=kind; t->value=val; t->line=line; t->col=col;
    vec_push(&L->toks,t);
}

static void lx_string(Lexer *L){
    int line=L->line, col=L->col;
    lx_adv(L); /* opening quote */
    Buf out={0};
    for(;;){
        if(L->i>=L->n) die_at(L->file,line,col,"unterminated string literal");
        char c=lx_adv(L);
        if(c=='"') break;
        if(c=='\\'){
            char e=lx_adv(L); char r;
            switch(e){ case 'n':r='\n';break; case 't':r='\t';break; case 'r':r='\r';break;
                case '\\':r='\\';break; case '"':r='"';break; case '0':r='\0';break; default:r=e; }
            buf_addn(&out,&r,1);
        } else buf_addn(&out,&c,1);
    }
    /* out.p may be NULL for empty string */
    lx_add(L,"string", out.p?out.p:xstrdup(""), line, col);
}
static void lx_number(Lexer *L){
    int line=L->line, col=L->col; size_t start=L->i; int is_float=0;
    while(L->i<L->n && isdigit((unsigned char)lx_peek(L,0))) lx_adv(L);
    if(lx_peek(L,0)=='.' && isdigit((unsigned char)lx_peek(L,1))){
        is_float=1; lx_adv(L);
        while(L->i<L->n && isdigit((unsigned char)lx_peek(L,0))) lx_adv(L);
    }
    char *text=xstrndup(L->src+start, L->i-start);
    lx_add(L, is_float?"float":"int", text, line, col);
}
static void lx_word(Lexer *L){
    int line=L->line, col=L->col; size_t start=L->i;
    while(L->i<L->n){ char c=lx_peek(L,0); if(isalnum((unsigned char)c)||c=='_') lx_adv(L); else break; }
    char *text=xstrndup(L->src+start, L->i-start);
    int kw=set_has(KEYWORDS,(int)(sizeof KEYWORDS/sizeof*KEYWORDS),text);
    lx_add(L, kw?"kw":"id", text, line, col);
}
static int lx_operator(Lexer *L){
    int line=L->line, col=L->col;
    for(size_t k=0;k<sizeof OPERATORS/sizeof*OPERATORS;k++){
        const char *op=OPERATORS[k]; size_t ol=strlen(op);
        if(L->i+ol<=L->n && memcmp(L->src+L->i,op,ol)==0){
            for(size_t q=0;q<ol;q++) lx_adv(L);
            lx_add(L,"op",op,line,col);
            return 1;
        }
    }
    return 0;
}
static Token **tokenize(const char *src,const char *file,int *count){
    Lexer L; memset(&L,0,sizeof L);
    L.src=src; L.n=strlen(src); L.file=file; L.i=0; L.line=1; L.col=1;
    while(L.i<L.n){
        char c=lx_peek(&L,0);
        if(c==' '||c=='\t'||c=='\r'||c=='\n'){ lx_adv(&L); continue; }
        if(c=='/'&&lx_peek(&L,1)=='/'){ while(L.i<L.n && lx_peek(&L,0)!='\n') lx_adv(&L); continue; }
        if(c=='/'&&lx_peek(&L,1)=='*'){
            lx_adv(&L); lx_adv(&L);
            while(L.i<L.n && !(lx_peek(&L,0)=='*'&&lx_peek(&L,1)=='/')) lx_adv(&L);
            if(L.i>=L.n) die_at(L.file,L.line,L.col,"unterminated block comment");
            lx_adv(&L); lx_adv(&L); continue;
        }
        if(c=='"'){ lx_string(&L); continue; }
        if(isdigit((unsigned char)c)){ lx_number(&L); continue; }
        if(isalpha((unsigned char)c)||c=='_'){ lx_word(&L); continue; }
        if(!lx_operator(&L)) die_at(L.file,L.line,L.col,"unexpected character '%c'",c);
    }
    lx_add(&L,"eof","",L.line,L.col);
    *count=L.toks.len;
    return (Token**)L.toks.data;
}

/* ===================================================================== */
/* Parser                                                                */
/* ===================================================================== */
static const char *BINOPS[] = {"+","-","*","/","%","==","!=","<","<=",">",">=","and","or"};
static int is_binop_tok(Token *t){
    if(!(strcmp(t->kind,"op")==0 || strcmp(t->kind,"kw")==0)) return 0;
    return set_has(BINOPS,(int)(sizeof BINOPS/sizeof*BINOPS),t->value);
}

typedef struct { Token **toks; int n, pos; const char *file; } Parser;

static Token *P_cur(Parser *P){ return P->toks[P->pos]; }
static Token *P_peek(Parser *P,int n){ int i=P->pos+n; return i<P->n ? P->toks[i] : P->toks[P->n-1]; }
static int P_at_end(Parser *P){ return strcmp(P_cur(P)->kind,"eof")==0; }
static void P_err(Parser *P, Token *t, const char *fmt, ...){
    if(!t) t=P_cur(P);
    va_list ap; va_start(ap,fmt);
    char *msg; { va_list a2; va_copy(a2,ap); int n=vsnprintf(NULL,0,fmt,ap); va_end(ap);
        msg=(char*)xmalloc((size_t)n+1); vsnprintf(msg,(size_t)n+1,fmt,a2); va_end(a2); }
    die_at(P->file,t->line,t->col,"%s",msg);
}
static int P_check(Parser *P,const char *kind,const char *val){
    Token *t=P_cur(P);
    if(strcmp(t->kind,kind)!=0) return 0;
    return val==NULL || strcmp(t->value,val)==0;
}
static int P_check_kw(Parser *P,const char *v){ return P_check(P,"kw",v); }
static int P_check_op(Parser *P,const char *v){ return P_check(P,"op",v); }
static Token *P_advance(Parser *P){ Token *t=P_cur(P); if(!P_at_end(P)) P->pos++; return t; }
static Token *P_match_op(Parser *P,const char *v){ return P_check_op(P,v)?P_advance(P):NULL; }
static Token *P_match_kw(Parser *P,const char *v){ return P_check_kw(P,v)?P_advance(P):NULL; }
static Token *P_expect_op(Parser *P,const char *v){
    if(!P_check_op(P,v)) P_err(P,NULL,"expected '%s' but found '%s'",v,P_cur(P)->value);
    return P_advance(P);
}
static Token *P_expect_kw(Parser *P,const char *v){
    if(!P_check_kw(P,v)) P_err(P,NULL,"expected '%s' but found '%s'",v,P_cur(P)->value);
    return P_advance(P);
}
static int P_is_keyword(const char *v){
    for(size_t i=0;i<sizeof(KEYWORDS)/sizeof(KEYWORDS[0]);i++) if(strcmp(KEYWORDS[i],v)==0) return 1;
    return 0;
}
static Token *P_expect_id(Parser *P){
    if(strcmp(P_cur(P)->kind,"id")!=0){
        if(P_is_keyword(P_cur(P)->value)) P_err(P,NULL,"'%s' is a reserved keyword and cannot be used as a name",P_cur(P)->value);
        P_err(P,NULL,"expected identifier but found '%s'",P_cur(P)->value);
    }
    return P_advance(P);
}

static TypeRef *parse_type(Parser *P);
static Node *parse_expression(Parser *P);
static Node *parse_unary(Parser *P);
static Node *parse_postfix(Parser *P);
static Node *parse_primary(Parser *P);
/* lexical dirname matching the Python port: last '/' or '\\' separator */
static const char *src_dirname(const char *p){
    const char *s1=strrchr(p,'/'), *s2=strrchr(p,'\\');
    const char *s = s1>s2 ? s1 : s2;
    if(!s) return xstrdup(".");
    if(s==p){ char *r=(char*)xmalloc(2); r[0]=*p; r[1]=0; return r; }
    return xstrndup(p,(size_t)(s-p));
}
static Node **parse_block(Parser *P,int *count);
static Node *parse_statement(Parser *P);

static TypeRef *parse_type(Parser *P){
    Token *tok=P_cur(P);
    if(strcmp(tok->kind,"id")!=0) P_err(P,tok,"expected a type name, found '%s'",tok->value);
    const char *name=P_advance(P)->value;
    Vec args={0};
    if(P_match_op(P,"[")){
        vec_push(&args,parse_type(P));
        while(P_match_op(P,",")) vec_push(&args,parse_type(P));
        P_expect_op(P,"]");
    }
    TypeRef *r=(TypeRef*)xmalloc(sizeof(TypeRef));
    r->name=name; r->args=(TypeRef**)args.data; r->nargs=args.len; r->line=tok->line; r->col=tok->col;
    r->nullable = P_match_op(P,"?")!=NULL;
    return r;
}

static Param *parse_param(Parser *P){
    Token *nm=P_expect_id(P);
    P_expect_op(P,":");
    TypeRef *t=parse_type(P);
    Param *p=(Param*)xmalloc(sizeof(Param)); p->name=nm->value; p->type=t; p->line=nm->line; p->col=nm->col;
    return p;
}

static Use *parse_use(Parser *P){
    Token *kw=P_expect_kw(P,"use");
    Use *u=(Use*)xmalloc(sizeof(Use)); u->name=NULL; u->url=NULL; u->path=NULL; u->line=kw->line; u->col=kw->col;
    if(strcmp(P_cur(P)->kind,"string")==0){
        const char *s=P_advance(P)->value; P_expect_op(P,";");
        /* A quoted `use` target is either a remote URL (reported, not yet
           fetched) or a local path -- e.g. "../Totp" or "../cmm-totp/Totp",
           resolved relative to the file containing this `use`. */
        if(strncmp(s,"http://",7)==0 || strncmp(s,"https://",8)==0) u->url=s;
        else u->path=s;
        return u;
    }
    Token *nm=P_expect_id(P);
    if(P_check_kw(P,"as")||P_check_op(P,"*")||P_check_op(P,"{"))
        P_err(P,NULL,"only whole classes may be imported; aliases and wildcards are not allowed");
    P_expect_op(P,";");
    u->name=nm->value; return u;
}

static ClassVar *parse_classvar(Parser *P){
    Token *at=P_expect_op(P,"@");
    Token *nm=P_expect_id(P);
    P_expect_op(P,":");
    TypeRef *t=parse_type(P);
    P_expect_op(P,";");
    ClassVar *v=(ClassVar*)xmalloc(sizeof(ClassVar)); v->name=nm->value; v->type=t; v->line=at->line; v->col=at->col;
    return v;
}

static Function *parse_function(Parser *P,int in_native_class){
    Token *kw=P_expect_kw(P,"fn");
    Token *nm=P_expect_id(P);
    P_expect_op(P,"(");
    Vec params={0};
    if(!P_check_op(P,")")){
        vec_push(&params,parse_param(P));
        while(P_match_op(P,",")){ if(P_check_op(P,")")) break; vec_push(&params,parse_param(P)); }
    }
    P_expect_op(P,")");
    TypeRef *ret=NULL;
    if(P_match_op(P,"->")) ret=parse_type(P);
    Function *f=(Function*)xmalloc(sizeof(Function)); memset(f,0,sizeof *f);
    f->name=nm->value; f->params=(Param**)params.data; f->nparams=params.len; f->ret=ret;
    f->line=kw->line; f->col=kw->col;
    if(P_check_op(P,";")){ P_advance(P); f->is_native=1; f->body=NULL; f->nbody=0; return f; }
    int nb; Node **body=parse_block(P,&nb);
    P_match_op(P,";");
    f->body=body; f->nbody=nb; f->is_native=in_native_class;
    return f;
}

static Module *parse_module(Parser *P){
    int is_native = P_match_kw(P,"native")!=NULL;
    Token *ckw=P_expect_kw(P,"class");
    Token *nm=P_expect_id(P);
    P_expect_op(P,";");
    Vec uses={0}, vars={0}, funcs={0};
    while(!P_at_end(P)){
        if(P_check_kw(P,"use")) vec_push(&uses,parse_use(P));
        else if(P_check_op(P,"@")) vec_push(&vars,parse_classvar(P));
        else if(P_check_kw(P,"fn")) vec_push(&funcs,parse_function(P,is_native));
        else P_err(P,NULL,"expected 'use', a '@variable', or 'fn' at class scope, found '%s'",P_cur(P)->value);
    }
    Module *m=(Module*)xmalloc(sizeof(Module)); memset(m,0,sizeof *m);
    m->classname=nm->value; m->is_native=is_native;
    m->uses=(Use**)uses.data; m->nuses=uses.len;
    m->vars=(ClassVar**)vars.data; m->nvars=vars.len;
    m->funcs=(Function**)funcs.data; m->nfuncs=funcs.len;
    m->line=ckw->line; m->col=ckw->col;
    return m;
}

static Node **parse_block(Parser *P,int *count){
    P_expect_op(P,"{");
    Vec v={0};
    while(!P_check_op(P,"}") && !P_at_end(P)) vec_push(&v,parse_statement(P));
    P_expect_op(P,"}");
    *count=v.len; return (Node**)v.data;
}

/* True at '(' immediately followed by 'let', i.e. an
   'if (let NAME = EXPR)' / 'while (let NAME = EXPR)' condition. */
static int P_at_let_binding(Parser *P){
    return P_check_op(P,"(") && strcmp(P_peek(P,1)->kind,"kw")==0 && strcmp(P_peek(P,1)->value,"let")==0;
}
/* '(' let NAME = EXPR ')'  ->  cond expr, *bind_out = NAME */
static Node *parse_let_binding(Parser *P, const char **bind_out){
    P_expect_op(P,"(");
    P_expect_kw(P,"let");
    const char *name=P_expect_id(P)->value;
    P_expect_op(P,"=");
    Node *cond=parse_expression(P);
    P_expect_op(P,")");
    *bind_out=name;
    return cond;
}
static Node *parse_if(Parser *P){
    Token *kw=P_expect_kw(P,"if");
    const char *bind=NULL;
    Node *cond = P_at_let_binding(P) ? parse_let_binding(P,&bind) : parse_expression(P);
    int nthen; Node **then=parse_block(P,&nthen);
    Node *n=node_new(N_IF,kw->line,kw->col);
    n->a=cond; n->body=then; n->nbody=nthen; n->has_else=0; n->name=bind;
    P_match_op(P,";");
    if(P_match_kw(P,"else")){
        n->has_else=1;
        if(P_check_kw(P,"if")){ Node *inner=parse_if(P); Node **e=(Node**)xmalloc(sizeof(Node*)); e[0]=inner; n->els=e; n->nels=1; }
        else { int ne; Node **e=parse_block(P,&ne); n->els=e; n->nels=ne; P_match_op(P,";"); }
    }
    return n;
}
static Node *parse_while(Parser *P){
    Token *kw=P_expect_kw(P,"while");
    const char *bind=NULL;
    Node *cond = P_at_let_binding(P) ? parse_let_binding(P,&bind) : parse_expression(P);
    int nb; Node **body=parse_block(P,&nb);
    P_match_op(P,";");
    Node *n=node_new(N_WHILE,kw->line,kw->col); n->a=cond; n->body=body; n->nbody=nb; n->name=bind; return n;
}
static Node *parse_for(Parser *P){
    Token *kw=P_expect_kw(P,"for");
    Token *var=P_expect_id(P);
    P_expect_kw(P,"in");
    Node *it=parse_expression(P);
    int nb; Node **body=parse_block(P,&nb);
    P_match_op(P,";");
    Node *n=node_new(N_FOR,kw->line,kw->col); n->name=var->value; n->a=it; n->body=body; n->nbody=nb; return n;
}
static Node *parse_return(Parser *P){
    Token *kw=P_expect_kw(P,"return");
    Node *val=NULL;
    if(!P_check_op(P,";")) val=parse_expression(P);
    P_expect_op(P,";");
    Node *n=node_new(N_RETURN,kw->line,kw->col); n->a=val; return n;
}
static Node *parse_uselock(Parser *P){
    Token *kw=P_expect_kw(P,"use");
    Vec names={0};
    P_expect_op(P,"@"); vec_push(&names,(void*)P_expect_id(P)->value);
    while(P_match_op(P,",")){ P_expect_op(P,"@"); vec_push(&names,(void*)P_expect_id(P)->value); }
    int nb; Node **body=parse_block(P,&nb);
    P_match_op(P,";");
    Node *n=node_new(N_USELOCK,kw->line,kw->col);
    n->svars=(const char**)names.data; n->nsvars=names.len; n->body=body; n->nbody=nb; return n;
}

/* let NAME = EXPR else { ...must diverge... }  -- the "bail" unwrap. NAME is
   bound (bare, unwrapped) only in the code that follows; it is not visible
   inside the else-block. */
static Node *parse_let_else(Parser *P){
    Token *kw=P_expect_kw(P,"let");
    const char *name=P_expect_id(P)->value;
    P_expect_op(P,"=");
    Node *value=parse_expression(P);
    P_expect_kw(P,"else");
    int nb; Node **body=parse_block(P,&nb);
    P_match_op(P,";");
    Node *n=node_new(N_LETELSE,kw->line,kw->col);
    n->name=name; n->a=value; n->body=body; n->nbody=nb;
    return n;
}

static Node *parse_statement(Parser *P){
    if(P_check_kw(P,"if")) return parse_if(P);
    if(P_check_kw(P,"while")) return parse_while(P);
    if(P_check_kw(P,"for")) return parse_for(P);
    if(P_check_kw(P,"return")) return parse_return(P);
    if(P_check_kw(P,"use")) return parse_uselock(P);
    if(P_check_kw(P,"let")) return parse_let_else(P);

    Token *start=P_cur(P);
    Node *lhs=parse_expression(P);

    if(P_match_op(P,":")){
        if(lhs->kind!=N_NAME) P_err(P,start,"empty declaration must name a simple variable");
        TypeRef *t=parse_type(P); P_expect_op(P,";");
        Node *n=node_new(N_EMPTYDECL,start->line,start->col); n->name=lhs->name; n->tref=t; return n;
    }
    if(P_match_op(P,"=")){
        Node *val=parse_expression(P); P_expect_op(P,";");
        if(!(lhs->kind==N_NAME||lhs->kind==N_CLASSVARREF||lhs->kind==N_INDEX))
            P_err(P,start,"invalid assignment target");
        Node *n=node_new(N_ASSIGN,start->line,start->col); n->a=lhs; n->b=val; n->declares=0; return n;
    }
    if(P_check_op(P,"++")||P_check_op(P,"--")){
        const char *op=P_advance(P)->value; P_expect_op(P,";");
        if(!(lhs->kind==N_NAME||lhs->kind==N_CLASSVARREF)) P_err(P,start,"'++'/'--' require a variable");
        Node *n=node_new(N_INCDEC,start->line,start->col); n->a=lhs; n->op=op; return n;
    }
    P_expect_op(P,";");
    Node *n=node_new(N_EXPRSTMT,start->line,start->col); n->a=lhs; return n;
}

static Node *parse_expression(Parser *P){
    Node *left=parse_unary(P);
    Token *t=P_cur(P);
    if(is_binop_tok(t)){
        const char *op=P_advance(P)->value;
        Node *right=parse_unary(P);
        if(is_binop_tok(P_cur(P)))
            P_err(P,NULL,"compound expression must be grouped with parentheses (e.g. 'a + (b * c)')");
        Node *n=node_new(N_BINARY,left->line,left->col); n->op=op; n->a=left; n->b=right; return n;
    }
    return left;
}
static Node *parse_unary(Parser *P){
    if(P_check_kw(P,"not")){ Token *t=P_advance(P); Node *n=node_new(N_UNARY,t->line,t->col); n->op="not"; n->a=parse_unary(P); return n; }
    if(P_check_op(P,"-")){ Token *t=P_advance(P); Node *n=node_new(N_UNARY,t->line,t->col); n->op="-"; n->a=parse_unary(P); return n; }
    if(P_check_kw(P,"empty")){ Token *t=P_advance(P); P_expect_op(P,"("); Node *e=parse_expression(P); P_expect_op(P,")");
        Node *n=node_new(N_EMPTYCHECK,t->line,t->col); n->a=e; return n; }
    return parse_postfix(P);
}
static Node **parse_args(Parser *P,int *count){
    P_expect_op(P,"(");
    Vec v={0};
    if(!P_check_op(P,")")){
        vec_push(&v,parse_expression(P));
        while(P_match_op(P,",")){ if(P_check_op(P,")")) break; vec_push(&v,parse_expression(P)); }
    }
    P_expect_op(P,")");
    *count=v.len; return (Node**)v.data;
}
static Node *parse_postfix(Parser *P){
    Node *e=parse_primary(P);
    for(;;){
        if(P_match_op(P,".")){
            Token *nm=P_expect_id(P);
            Node *m=node_new(N_MEMBER,e->line,e->col); m->a=e; m->name=nm->value; e=m;
        } else if(P_check_op(P,"[")){
            P_advance(P); Node *idx=parse_expression(P); P_expect_op(P,"]");
            Node *ix=node_new(N_INDEX,e->line,e->col); ix->a=e; ix->b=idx; e=ix;
        } else if(P_check_op(P,"(")){
            int na; Node **args=parse_args(P,&na);
            Node *c=node_new(N_CALL,e->line,e->col); c->callee=e; c->items=args; c->nitems=na;
            c->call_kind=""; c->target_class=""; c->method=""; e=c;
        } else break;
    }
    return e;
}
static Node *parse_list_literal(Parser *P){
    Token *t=P_expect_op(P,"[");
    Vec v={0};
    if(!P_check_op(P,"]")){
        vec_push(&v,parse_expression(P));
        while(P_match_op(P,",")){ if(P_check_op(P,"]")) break; vec_push(&v,parse_expression(P)); }
    }
    P_expect_op(P,"]");
    Node *n=node_new(N_LISTLIT,t->line,t->col); n->items=(Node**)v.data; n->nitems=v.len; return n;
}
static Node *parse_dict_literal(Parser *P){
    Token *t=P_expect_op(P,"{");
    Vec keys={0}, vals={0};
    if(!P_check_op(P,"}")){
        Node *k=parse_expression(P); P_expect_op(P,":"); Node *vv=parse_expression(P);
        vec_push(&keys,k); vec_push(&vals,vv);
        while(P_match_op(P,",")){ if(P_check_op(P,"}")) break;
            k=parse_expression(P); P_expect_op(P,":"); vv=parse_expression(P);
            vec_push(&keys,k); vec_push(&vals,vv); }
    }
    P_expect_op(P,"}");
    Node *n=node_new(N_DICTLIT,t->line,t->col);
    n->items=(Node**)keys.data; n->nitems=keys.len; n->items2=(Node**)vals.data; n->nitems2=vals.len; return n;
}
static Node *parse_primary(Parser *P){
    Token *t=P_cur(P);
    if(strcmp(t->kind,"int")==0){ P_advance(P); Node *n=node_new(N_INT,t->line,t->col); n->sval=t->value; n->ival=strtoll(t->value,NULL,10); return n; }
    if(strcmp(t->kind,"float")==0){ P_advance(P); Node *n=node_new(N_FLOAT,t->line,t->col); n->sval=t->value; n->fval=strtod(t->value,NULL); return n; }
    if(strcmp(t->kind,"string")==0){ P_advance(P); Node *n=node_new(N_STRING,t->line,t->col); n->sval=t->value; return n; }
    if(P_check_kw(P,"true")){ P_advance(P); Node *n=node_new(N_BOOL,t->line,t->col); n->bval=1; return n; }
    if(P_check_kw(P,"false")){ P_advance(P); Node *n=node_new(N_BOOL,t->line,t->col); n->bval=0; return n; }
    if(P_check_kw(P,"run")){ P_advance(P); if(P_check_op(P,"=")||P_check_op(P,",")||P_check_op(P,")")) P_err(P,t,"'run' is a reserved keyword and cannot be used as a name"); Node *call=parse_postfix(P);
        if(call->kind!=N_CALL) P_err(P,t,"'run' must be followed by a call expression");
        Node *n=node_new(N_RUN,t->line,t->col); n->a=call; return n; }
    if(P_check_kw(P,"wait")){ P_advance(P); if(P_check_op(P,"=")||P_check_op(P,",")||P_check_op(P,")")) P_err(P,t,"'wait' is a reserved keyword and cannot be used as a name"); Node *job=parse_postfix(P);
        Node *n=node_new(N_WAIT,t->line,t->col); n->a=job; return n; }
    if(P_match_op(P,"(")){ Node *e=parse_expression(P); P_expect_op(P,")"); return e; }
    if(P_check_op(P,"[")) return parse_list_literal(P);
    if(P_check_op(P,"{")) return parse_dict_literal(P);
    if(P_check_op(P,"@")){ P_advance(P); Token *nm=P_expect_id(P); Node *n=node_new(N_CLASSVARREF,t->line,t->col); n->name=nm->value; return n; }
    if(strcmp(t->kind,"id")==0){ P_advance(P);
        if(strcmp(t->value,"__FILE__")==0){ Node *n=node_new(N_STRING,t->line,t->col); n->sval=P->file; return n; }
        if(strcmp(t->value,"__DIR__")==0){ Node *n=node_new(N_STRING,t->line,t->col); n->sval=src_dirname(P->file); return n; }
        Node *n=node_new(N_NAME,t->line,t->col); n->name=t->value; return n; }
    P_err(P,NULL,"unexpected '%s' in expression",t->value);
    return NULL;
}

static Module *parse_source(const char *src,const char *file){
    int nt; Token **toks=tokenize(src,file,&nt);
    Parser P; P.toks=toks; P.n=nt; P.pos=0; P.file=file;
    return parse_module(&P);
}

/* ===================================================================== */
/* Analyzer                                                              */
/* ===================================================================== */
static Vec g_program;            /* Module* */
static Module *A_cur_class;
static Function *A_cur_fn;
static const char *A_file;
/* Definite assignment (rule 3): names of bare-typed locals that have been
 * declared (via a bare `name: T;`) but not yet assigned on this path. A
 * flow property, not a lexical one -- reset per function. Every other way a
 * local comes into being (`x = expr;`, a nullable EmptyDecl, a let/if-let
 * bind) assigns atomically and never enters this set. Implemented as a
 * plain linear Vec of names, matching this file's existing set_has() style. */
static Vec g_unassigned;         /* const char* */
static int nameset_has(Vec *v, const char *n){
    for(int i=0;i<v->len;i++) if(strcmp((const char*)v->data[i],n)==0) return 1;
    return 0;
}
static void nameset_add(Vec *v, const char *n){ if(!nameset_has(v,n)) vec_push(v,(void*)n); }
static void nameset_remove(Vec *v, const char *n){
    for(int i=0;i<v->len;i++) if(strcmp((const char*)v->data[i],n)==0){
        for(int j=i;j<v->len-1;j++) v->data[j]=v->data[j+1];
        v->len--; return;
    }
}
static Vec nameset_copy(Vec *v){ Vec r={0}; for(int i=0;i<v->len;i++) vec_push(&r,v->data[i]); return r; }
static Vec nameset_union(Vec *a, Vec *b){
    Vec r=nameset_copy(a);
    for(int i=0;i<b->len;i++) nameset_add(&r,(const char*)b->data[i]);
    return r;
}
static const char *type_str(Type *t){ return sfmt("%s%s", t->name, t->nullable?"?":""); }
/* lint mode: collect all diagnostics instead of dying on the first */
static int g_collect=0;
static jmp_buf g_astmt_jmp;
static int g_astmt_active=0;
typedef struct { const char *file; int line, col; char *msg; } ADiag;
static ADiag g_adiags[1024];
static int g_nadiags=0;

static Module *find_class(const char *name){
    for(int i=0;i<g_program.len;i++){ Module *m=(Module*)g_program.data[i]; if(strcmp(m->classname,name)==0) return m; }
    return NULL;
}

typedef struct { const char *name; Type *type; } Binding;
/* Flat/function-level for ordinary locals (if/while/for bodies just reuse
 * the same Scope*, matching cmm's function-scoped locals). Only if-let/
 * while-let build a genuine child scope (see scope_child) so the unwrapped
 * name is invisible outside its then-block/body. */
typedef struct Scope { Vec b; struct Scope *parent; } Scope;
static Type *scope_get(Scope *s,const char *n){
    for(int i=0;i<s->b.len;i++){ Binding *bd=(Binding*)s->b.data[i]; if(strcmp(bd->name,n)==0) return bd->type; }
    if(s->parent) return scope_get(s->parent,n);
    return NULL;
}
static int scope_has(Scope *s,const char *n){ return scope_get(s,n)!=NULL; }
static void scope_declare(Scope *s,const char *n,Type *t){
    for(int i=0;i<s->b.len;i++){ Binding *bd=(Binding*)s->b.data[i]; if(strcmp(bd->name,n)==0){ bd->type=t; return; } }
    Binding *bd=(Binding*)xmalloc(sizeof(Binding)); bd->name=n; bd->type=t; vec_push(&s->b,bd);
}
static Scope *scope_child(Scope *parent){
    Scope *s=(Scope*)xmalloc(sizeof(Scope)); memset(&s->b,0,sizeof(Vec)); s->parent=parent; return s;
}

static void A_err(Node *n,const char *fmt,...){
    va_list ap; va_start(ap,fmt);
    char *m; { va_list a2; va_copy(a2,ap); int k=vsnprintf(NULL,0,fmt,ap); va_end(ap);
        m=(char*)xmalloc((size_t)k+1); vsnprintf(m,(size_t)k+1,fmt,a2); va_end(a2); }
    if(g_collect && g_astmt_active){
        if(g_nadiags < (int)(sizeof g_adiags/sizeof g_adiags[0])){
            g_adiags[g_nadiags].file=A_file; g_adiags[g_nadiags].line=n?n->line:0;
            g_adiags[g_nadiags].col=n?n->col:0; g_adiags[g_nadiags].msg=m; g_nadiags++;
        }
        longjmp(g_astmt_jmp, 1);
    }
    die_at(A_file, n?n->line:0, n?n->col:0, "%s", m);
}

static Type *classvar_type(const char *name, Node *node){
    ClassVar *v=mod_var(A_cur_class,name);
    if(!v) A_err(node,"@%s is not a declared class variable",name);
    return type_from_ref(v->type);
}
static int assignable(Type *target, Type *value){
    if(type_eq(target,value)) return 1;
    /* A bare value widens into an optional slot of the same shape. */
    if(target->nullable && !value->nullable) return assignable(type_bare(target),value);
    /* A possibly-absent value is never assignable to a definite slot --
     * that's the whole point; it must be unwrapped first. */
    if(!target->nullable && value->nullable) return 0;
    if(strcmp(target->name,"Data")==0||strcmp(value->name,"Data")==0) return 1;
    if(strcmp(target->name,"Float")==0&&strcmp(value->name,"Int")==0) return 1;
    if(strcmp(target->name,value->name)==0 &&
       (strcmp(target->name,"List")==0||strcmp(target->name,"Dict")==0||strcmp(target->name,"Job")==0)) return 1;
    return 0;
}
static void reject_nullable(Type *t, Node *node){
    if(t->nullable)
        A_err(node,"'%s' may be absent and must be unwrapped before use (use 'let ... else' or 'if (let ...)')",type_str(t));
}
static void reject_nullable_hint(Type *t, Node *node, const char *hint){
    if(t->nullable)
        A_err(node,"'%s' may be absent and must be unwrapped before use (use 'let ... else' or 'if (let ...)'); %s",type_str(t),hint);
}
/* Reject a nullable argument against a non-nullable parameter. Only
 * meaningful for cmm-defined functions, where params carry a real type;
 * native/stdlib calls (arity-only checked) are untouched. */
static void check_call_args(Node **args, int nargs, Param **params, int nparams){
    int n = nargs<nparams ? nargs : nparams;
    for(int i=0;i<n;i++){
        Type *at=args[i]->type;
        if(!at) continue;
        Type *pt=type_from_ref(params[i]->type);
        if(at->nullable && !pt->nullable)
            A_err(args[i],"cannot pass a possibly-absent value (%s) as parameter '%s' of type %s; unwrap it first ('let ... else' or 'if (let ...)')",
                  type_str(at), params[i]->name, type_str(pt));
    }
}
/* Minimal, conservative check that a block never falls through: its last
 * statement is a return, or an if/else where both branches diverge. Doesn't
 * try to recognize every diverging form (an infinite while(true), Sys.exit(),
 * ...) -- a known, documented limit. */
static int stmt_diverges(Node **stmts, int n){
    if(n==0) return 0;
    Node *last=stmts[n-1];
    if(last->kind==N_RETURN) return 1;
    if(last->kind==N_IF && last->has_else)
        return stmt_diverges(last->body,last->nbody) && stmt_diverges(last->els,last->nels);
    return 0;
}

static Type *infer(Node *e, Scope *sc);

static int is_cmp_or_logic(const char *op){
    return strcmp(op,"==")==0||strcmp(op,"!=")==0||strcmp(op,"<")==0||strcmp(op,"<=")==0||
           strcmp(op,">")==0||strcmp(op,">=")==0||strcmp(op,"and")==0||strcmp(op,"or")==0;
}

static Type *infer_call(Node *e, Scope *sc){
    Node *callee=e->callee;
    if(callee->kind==N_NAME && !scope_has(sc,callee->name)){
        const char *name=callee->name;
        if(find_class(name) && !is_native_ns(name)){
            e->call_kind="ctor"; e->target_class=name;
            for(int i=0;i<e->nitems;i++) infer(e->items[i],sc);
            return type0(name);
        }
        Function *f=mod_func(A_cur_class,name);
        if(f){
            e->call_kind="self_method"; e->target_class=A_cur_class->classname; e->method=name;
            for(int i=0;i<e->nitems;i++) infer(e->items[i],sc);
            check_call_args(e->items,e->nitems,f->params,f->nparams);
            return func_ret_type(f);
        }
        A_err(e,"unknown function or class '%s'",name);
    }
    if(callee->kind==N_MEMBER){
        Node *target=callee->a; const char *method=callee->name;
        if(target->kind==N_NAME && !scope_has(sc,target->name) && is_native_ns(target->name)){
            NSMethod *nm=ns_lookup(target->name,method);
            if(!nm) A_err(e,"%s has no method '%s'",target->name,method);
            if(nm->arity>=0 && e->nitems!=nm->arity)
                A_err(e,"%s.%s expects %d argument(s), got %d",target->name,method,nm->arity,e->nitems);
            for(int i=0;i<e->nitems;i++) infer(e->items[i],sc);
            e->call_kind="native"; e->target_class=target->name; e->method=method;
            return *nm->ret;
        }
        if(target->kind==N_NAME && !scope_has(sc,target->name) && find_class(target->name) && !is_native_ns(target->name)){
            Module *cm=find_class(target->name);
            Function *f=mod_func(cm,method);
            if(!f) A_err(e,"class %s has no static method '%s'",target->name,method);
            for(int i=0;i<e->nitems;i++) infer(e->items[i],sc);
            check_call_args(e->items,e->nitems,f->params,f->nparams);
            e->call_kind="static"; e->target_class=target->name; e->method=method;
            return func_ret_type(f);
        }
        Type *recv=infer(target,sc);
        reject_nullable(recv,target);
        for(int i=0;i<e->nitems;i++) infer(e->items[i],sc);
        const char *base=recv->name;
        VMethod *vmth=vm_lookup(base,method);
        if(vmth){
            Type *ret=*vmth->ret;
            if(ret==T_ELEM) ret = recv->nargs>0 ? recv->args[0] : T_DATA;
            else if(ret==T_VAL) ret = recv->nargs>1 ? recv->args[1] : T_DATA;
            else if(ret==T_VAL_OPT) ret = type_opt(recv->nargs>1 ? recv->args[1] : T_DATA);
            if(vmth->arity>=0 && e->nitems!=vmth->arity)
                A_err(e,"%s.%s expects %d argument(s), got %d",base,method,vmth->arity,e->nitems);
            e->call_kind="value_method"; e->target_class=base; e->method=method;
            return ret;
        }
        Module *cm=find_class(base);
        if(cm){
            Function *f=mod_func(cm,method);
            if(!f) A_err(e,"class %s has no method '%s'",base,method);
            check_call_args(e->items,e->nitems,f->params,f->nparams);
            e->call_kind="method"; e->target_class=base; e->method=method;
            return func_ret_type(f);
        }
        A_err(e,"type %s has no method '%s'",recv->name,method);
    }
    A_err(e,"invalid call");
    return T_VOID;
}

static Type *infer(Node *e, Scope *sc){
    Type *t=NULL;
    switch(e->kind){
    case N_INT:    t=T_INT; break;
    case N_FLOAT:  t=T_FLOAT; break;
    case N_STRING: t=T_STRING; break;
    case N_BOOL:   t=T_BOOL; break;
    case N_LISTLIT: {
        Type *elem=NULL; int uniform=1;
        for(int i=0;i<e->nitems;i++){ Type *it=infer(e->items[i],sc); if(i==0) elem=it; else if(!type_eq(it,elem)) uniform=0; }
        if(e->nitems==0||!uniform) elem=T_DATA;
        t=list_of(elem); break;
    }
    case N_DICTLIT: {
        for(int i=0;i<e->nitems;i++) infer(e->items[i],sc);
        Type *val=NULL; int uniform=1;
        for(int i=0;i<e->nitems2;i++){ Type *vt=infer(e->items2[i],sc); if(i==0) val=vt; else if(!type_eq(vt,val)) uniform=0; }
        if(e->nitems2==0||!uniform) val=T_DATA;
        t=dict_of(T_STRING,val); break;
    }
    case N_NAME: {
        if(nameset_has(&g_unassigned,e->name)) A_err(e,"'%s' is read before it is assigned a value",e->name);
        Type *st=scope_get(sc,e->name);
        if(st) { t=st; break; }
        if(is_native_ns(e->name)||is_native_cls(e->name)){ t=namespace_of(e->name); break; }
        if(find_class(e->name)){ t=namespace_of(e->name); break; }
        A_err(e,"undefined name '%s'",e->name); break;
    }
    case N_CLASSVARREF: t=classvar_type(e->name,e); break;
    case N_UNARY: { Type *ot=infer(e->a,sc); reject_nullable(ot,e->a); t = strcmp(e->op,"not")==0 ? T_BOOL : ot; break; }
    case N_EMPTYCHECK: {
        Type *ot=infer(e->a,sc);
        /* empty(x) is a container/falsy check, never a presence check --
           keeping it rejecting T? is what stops the two features from
           blurring back into "reinvented sentinel with better branding". */
        reject_nullable_hint(ot,e->a,"use 'let ... else' or 'if (let ...)' instead of empty() to test presence");
        t=T_BOOL; break;
    }
    case N_BINARY: {
        Type *lt=infer(e->a,sc), *rt=infer(e->b,sc);
        reject_nullable(lt,e->a); reject_nullable(rt,e->b);
        if(is_cmp_or_logic(e->op)){ t=T_BOOL; break; }
        if(strcmp(e->op,"+")==0 && (type_eq(lt,T_STRING)||type_eq(rt,T_STRING))){ t=T_STRING; break; }
        if(type_eq(lt,T_FLOAT)||type_eq(rt,T_FLOAT)){ t=T_FLOAT; break; }
        if(type_eq(lt,T_INT)&&type_eq(rt,T_INT)){ t=T_INT; break; }
        if(type_eq(lt,T_DATA)||type_eq(rt,T_DATA)){ t=T_DATA; break; }
        t=lt; break;
    }
    case N_INDEX: {
        Type *tt=infer(e->a,sc); reject_nullable(tt,e->a);
        Type *it=infer(e->b,sc); reject_nullable(it,e->b);
        if(strcmp(tt->name,"List")==0) t = tt->nargs>0 ? tt->args[0] : T_DATA;
        else if(strcmp(tt->name,"Dict")==0) t = tt->nargs>1 ? tt->args[1] : T_DATA;
        else if(strcmp(tt->name,"String")==0) t=T_STRING;
        else if(strcmp(tt->name,"Data")==0) t=T_DATA;
        else A_err(e,"cannot index a value of type %s",tt->name);
        break;
    }
    case N_MEMBER: {
        Type *tt=infer(e->a,sc); reject_nullable(tt,e->a);
        if(strcmp(tt->name,"Data")==0) t=T_DATA;
        else A_err(e,"'%s' must be called as a method",e->name);
        break;
    }
    case N_RUN: { Type *ct=infer(e->a,sc); t=job_of(type_eq(ct,T_VOID)?T_DATA:ct); break; }
    case N_WAIT: {
        Type *jt=infer(e->a,sc);
        if(strcmp(jt->name,"Job")==0) t = jt->nargs>0 ? jt->args[0] : T_DATA;
        else A_err(e,"'wait' expects a Job, got %s",jt->name);
        break;
    }
    case N_CALL: t=infer_call(e,sc); break;
    default: A_err(e,"cannot analyze expression kind %d",e->kind);
    }
    e->type=t;
    return t;
}

static void analyze_block(Node **stmts,int n,Scope *sc);

/* Analyze a then/else pair, merging the definite-assignment state: a name is
 * still-unassigned afterward only if unassigned on BOTH paths (an absent
 * else leaves the pre-branch state unchanged). */
static void da_branch(Node **then_body,int nthen,Scope *then_scope,
                       Node **else_body,int nels,int has_else,Scope *else_scope){
    Vec before=nameset_copy(&g_unassigned);
    analyze_block(then_body,nthen,then_scope);
    Vec after_then=g_unassigned;
    g_unassigned=nameset_copy(&before);
    Vec after_else;
    if(has_else){
        analyze_block(else_body,nels,else_scope);
        after_else=g_unassigned;
    } else {
        after_else=before;
    }
    g_unassigned=nameset_union(&after_then,&after_else);
}
/* A while/for body may run zero times, so nothing it assigns can be
 * credited as definitely-assigned afterward -- analyze it (for internal
 * read-before-write errors), then restore the pre-loop state. */
static void da_loop(Node **body,int n,Scope *scope){
    Vec before=nameset_copy(&g_unassigned);
    analyze_block(body,n,scope);
    g_unassigned=before;
}

static void analyze_stmt(Node *s, Scope *sc){
    switch(s->kind){
    case N_ASSIGN: {
        Type *vt=T_DATA;
        if(g_collect){
            /* analyze the RHS under a nested setjmp; if it errors, still declare
               a new simple target as permissive so later uses don't cascade. */
            jmp_buf save; int prev=g_astmt_active;
            memcpy(save, g_astmt_jmp, sizeof(jmp_buf));
            g_astmt_active=1;
            if(setjmp(g_astmt_jmp)==0){
                vt=infer(s->b,sc);
                g_astmt_active=prev; memcpy(g_astmt_jmp, save, sizeof(jmp_buf));
            } else {
                g_astmt_active=prev; memcpy(g_astmt_jmp, save, sizeof(jmp_buf));
                if(s->a->kind==N_NAME && !scope_has(sc,s->a->name))
                    scope_declare(sc, s->a->name, T_DATA);
                longjmp(g_astmt_jmp, 1);   /* abort this statement, keep going */
            }
        } else {
            vt=infer(s->b,sc);
        }
        Node *tgt=s->a;
        if(tgt->kind==N_NAME){
            Type *ex=scope_get(sc,tgt->name);
            if(!ex){
                if(type_eq(vt,T_VOID)) A_err(s,"cannot assign a value-less expression");
                scope_declare(sc,tgt->name,vt); s->declares=1; tgt->type=vt;
            } else {
                if(!type_eq(ex,vt) && !assignable(ex,vt))
                    A_err(s,"variable '%s' has type %s; cannot reassign it to %s (a local's type is fixed at first assignment)",tgt->name,ex->name,vt->name);
                tgt->type=ex;
            }
        } else if(tgt->kind==N_CLASSVARREF){
            Type *t=classvar_type(tgt->name,s); tgt->type=t;
            if(!assignable(t,vt)) A_err(s,"cannot assign %s to @%s of type %s",vt->name,tgt->name,t->name);
        } else if(tgt->kind==N_INDEX){
            infer(tgt,sc);
        } else A_err(s,"invalid assignment target");
        if(tgt->kind==N_NAME) nameset_remove(&g_unassigned,tgt->name);
        break;
    }
    case N_EMPTYDECL: {
        if(scope_has(sc,s->name)) A_err(s,"'%s' is already declared",s->name);
        Type *t=type_from_ref(s->tref);
        scope_declare(sc,s->name,t);
        if(!t->nullable && strcmp(t->name,"List")!=0 && strcmp(t->name,"Dict")!=0)
            /* rule 3: a bare local must be assigned before it's read. A
               nullable one needs no such tracking -- "not yet set" and "not
               there" are the same value. List/Dict are exempt too: an empty
               container is a real, unambiguous value, not a stand-in for
               "unset" the way a scalar zero/""/false is -- declaring
               `xs: List[T];` and immediately accumulating into it is the
               standard idiom. */
            nameset_add(&g_unassigned,s->name);
        break;
    }
    case N_INCDEC: {
        Type *t=infer(s->a,sc);
        reject_nullable(t,s->a);
        if(!type_is_numeric(t)) A_err(s,"'%s' requires a numeric variable, got %s",s->op,t->name);
        break;
    }
    case N_EXPRSTMT: infer(s->a,sc); break;
    case N_RETURN: {
        if(s->a==NULL) break;
        /* a return may carry any expression; codegen captures it into a
           __ret temporary before cmm_frame_leave, so no restriction here --
           but a possibly-absent value flowing out of a definite-return-type
           function is exactly the bug this feature exists to catch. */
        Type *rt=infer(s->a,sc);
        Type *want = A_cur_fn->ret ? type_from_ref(A_cur_fn->ret) : T_VOID;
        if(rt->nullable && !want->nullable)
            A_err(s,"cannot return a possibly-absent value (%s) where '%s' declares a definite %s; unwrap it first ('let ... else' or 'if (let ...)')",
                  type_str(rt), A_cur_fn->name, type_str(want));
        break;
    }
    case N_LETELSE: {
        Type *vt=infer(s->a,sc);
        if(!vt->nullable)
            A_err(s,"'let ... else' requires a possibly-absent (T?) expression on the right, got %s",type_str(vt));
        /* Analyze the else-block BEFORE binding the name: it runs exactly
           when there's no value, so it must not be able to see one. */
        Vec before=nameset_copy(&g_unassigned);
        analyze_block(s->body,s->nbody,sc);
        if(!stmt_diverges(s->body,s->nbody))
            A_err(s,"the 'else' block of 'let ... else' must return -- it runs when the value is absent, and control can't fall through without a value to bind");
        g_unassigned=before;   /* the else-block never falls through anyway */
        Type *bare=type_bare(vt);
        Type *existing=scope_get(sc,s->name);
        if(existing && !assignable(existing,bare))
            A_err(s,"'%s' has type %s; cannot rebind it to %s",s->name,type_str(existing),type_str(bare));
        scope_declare(sc,s->name,bare);
        break;
    }
    case N_IF: {
        if(s->name){
            Type *vt=infer(s->a,sc);
            if(!vt->nullable) A_err(s,"'if (let ...)' requires a possibly-absent (T?) expression, got %s",type_str(vt));
            Scope *inner=scope_child(sc);
            scope_declare(inner,s->name,type_bare(vt));
            da_branch(s->body,s->nbody,inner, s->els,s->nels,s->has_else,sc);
        } else {
            Type *ct=infer(s->a,sc);
            reject_nullable(ct,s->a);
            da_branch(s->body,s->nbody,sc, s->els,s->nels,s->has_else,sc);
        }
        break;
    }
    case N_WHILE: {
        if(s->name){
            Type *vt=infer(s->a,sc);
            if(!vt->nullable) A_err(s,"'while (let ...)' requires a possibly-absent (T?) expression, got %s",type_str(vt));
            Scope *inner=scope_child(sc);
            scope_declare(inner,s->name,type_bare(vt));
            da_loop(s->body,s->nbody,inner);
        } else {
            Type *ct=infer(s->a,sc);
            reject_nullable(ct,s->a);
            da_loop(s->body,s->nbody,sc);
        }
        break;
    }
    case N_FOR: {
        Type *it=infer(s->a,sc);
        reject_nullable(it,s->a);
        Type *elem;
        if(strcmp(it->name,"List")==0) elem = it->nargs>0 ? it->args[0] : T_DATA;
        else if(strcmp(it->name,"String")==0) elem=T_STRING;
        else if(strcmp(it->name,"Dict")==0) elem=T_STRING;
        else if(strcmp(it->name,"Data")==0) elem=T_DATA;
        else { A_err(s,"cannot iterate over a value of type %s",it->name); elem=T_DATA; }
        scope_declare(sc,s->name,elem); s->elem_type=elem;
        da_loop(s->body,s->nbody,sc);
        break;
    }
    case N_USELOCK:
        for(int i=0;i<s->nsvars;i++)
            if(!mod_var(A_cur_class,s->svars[i])) A_err(s,"'use' lock target @%s is not a class variable",s->svars[i]);
        analyze_block(s->body,s->nbody,sc);
        break;
    default: A_err(s,"cannot analyze statement kind %d",s->kind);
    }
}
static void analyze_block(Node **stmts,int n,Scope *sc){
    for(int i=0;i<n;i++){
        if(g_collect){
            jmp_buf save; int prev=g_astmt_active;
            memcpy(save, g_astmt_jmp, sizeof(jmp_buf));
            g_astmt_active=1;
            if(setjmp(g_astmt_jmp)==0) analyze_stmt(stmts[i],sc);
            g_astmt_active=prev;
            memcpy(g_astmt_jmp, save, sizeof(jmp_buf));
        } else {
            analyze_stmt(stmts[i],sc);
        }
    }
}

static void analyze_program(void){
    for(int i=0;i<g_program.len;i++){
        Module *m=(Module*)g_program.data[i];
        A_cur_class=m; A_file=sfmt("%s.cmm",m->classname);
        for(int j=0;j<m->nfuncs;j++){
            Function *fn=m->funcs[j];
            if(!fn->is_native && fn->body!=NULL && !m->is_native){
                A_cur_fn=fn;
                memset(&g_unassigned,0,sizeof g_unassigned);
                Scope sc; memset(&sc,0,sizeof sc);
                for(int p=0;p<fn->nparams;p++) scope_declare(&sc,fn->params[p]->name,type_from_ref(fn->params[p]->type));
                analyze_block(fn->body,fn->nbody,&sc);
            }
        }
    }
}

/* ===================================================================== */
/* Code generation                                                       */
/* ===================================================================== */
static const char *C_KEYWORDS[] = {
    "auto","break","case","char","const","continue","default","do","double",
    "else","enum","extern","float","for","goto","if","int","long","register",
    "return","short","signed","sizeof","static","struct","switch","typedef",
    "union","unsigned","void","volatile","while","self","restrict","inline","_Bool",
    /* C/C++ spellings and names that <windows.h>, <stdio.h>, <errno.h> etc. define as
       MACROS: a local called `near` or `min` would be rewritten by the preprocessor. */
    "bool","true","false","asm","typeof","alignof","alignas","noreturn",
    "near","far","huge","small","interface","min","max","IN","OUT","OPTIONAL",
    "NULL","TRUE","FALSE","BOOL","BYTE","WORD","DWORD","HANDLE","CONST","VOID",
    "CALLBACK","WINAPI","PASCAL","ERROR","EOF","errno","stdin","stdout","stderr",
    "cdecl","stdcall","fastcall","uuid","small_"
};
static char *cident(const char *name){
    if(set_has(C_KEYWORDS,(int)(sizeof C_KEYWORDS/sizeof*C_KEYWORDS),name)) return sfmt("lv_%s",name);
    return xstrdup(name);
}
static char *cstring(const char *s){
    Buf b={0}; buf_add(&b,"\"");
    for(const unsigned char *p=(const unsigned char*)s; *p; p++){
        unsigned char c=*p;
        if(c=='\\') buf_add(&b,"\\\\");
        else if(c=='"') buf_add(&b,"\\\"");
        else if(c=='\n') buf_add(&b,"\\n");
        else if(c=='\r') buf_add(&b,"\\r");
        else if(c=='\t') buf_add(&b,"\\t");
        else if(c>=32 && c<127){ char ch=(char)c; buf_addn(&b,&ch,1); }
        else buf_addf(&b,"\\%03o",c);
    }
    buf_add(&b,"\""); return b.p;
}

/* codegen state */
static Module **G_classes; static int G_nclasses;
static int G_classid(const char *name){ for(int i=0;i<G_nclasses;i++) if(strcmp(G_classes[i]->classname,name)==0) return i; return -1; }
static Vec G_thunks;          /* char* snippets */
static int G_tmp;
static Module *G_cur_class;
static int g_debug=0;   /* --debug / -g : #line maps + -O0 -g -DCMM_DEBUG */
typedef struct { char *lk; int count; } Lock;
static Vec G_lockstack;       /* Lock* */

static char *new_tmp(const char *prefix){ return sfmt("%s%d",prefix,++G_tmp); }

static void emit(Buf *out,const char *s){ buf_add(out,s); buf_add(out,"\n"); }

static char *proto(Module *m, Function *fn){
    Buf b={0};
    buf_addf(&b,"static CmmValue %s_%s(CmmValue self",cident(m->classname),fn->name);
    for(int i=0;i<fn->nparams;i++) buf_addf(&b,", CmmValue %s",cident(fn->params[i]->name));
    buf_add(&b,")");
    return b.p;
}

static char *typed_empty(TypeRef *r){
    if(r->nullable)
        /* An unset optional starts absent -- "not yet set" and "not there"
           are the same value, so no sentinel is needed here. */
        return xstrdup("cmm_empty()");
    const char *n=r->name;
    if(strcmp(n,"Int")==0) return xstrdup("cmm_int(0)");
    if(strcmp(n,"Float")==0) return xstrdup("cmm_float(0)");
    if(strcmp(n,"Bool")==0) return xstrdup("cmm_bool(0)");
    if(strcmp(n,"String")==0) return xstrdup("cmm_str(\"\")");
    if(strcmp(n,"List")==0) return xstrdup("cmm_new_list()");
    if(strcmp(n,"Dict")==0) return xstrdup("cmm_new_dict()");
    return xstrdup("cmm_empty()");
}

static char *gen_constructor(Module *m){
    Buf out={0}; char *cls=cident(m->classname); int nf=m->nvars;
    buf_addf(&out,"static CmmValue %s_new(void) {\n",cls);
    buf_addf(&out,"    CmmValue self = cmm_object_value(cmm_new_object(CLASS_%s, %d, 0));\n",cls,nf);
    for(int i=0;i<nf;i++) buf_addf(&out,"    self.obj->fields[%d] = %s;\n",i,typed_empty(m->vars[i]->type));
    buf_add(&out,"    return self;\n}");
    return out.p;
}

/* collect every local assigned/declared anywhere in the body */
static int name_in(Vec *v,const char *n){ for(int i=0;i<v->len;i++) if(strcmp((char*)v->data[i],n)==0) return 1; return 0; }
static void collect_walk(Node **stmts,int n,Vec *names,Vec *seen,Vec *params){
    for(int i=0;i<n;i++){
        Node *s=stmts[i];
        if(s->kind==N_ASSIGN && s->a->kind==N_NAME){
            const char *nm=s->a->name;
            if(!name_in(seen,nm)&&!name_in(params,nm)){ vec_push(seen,(void*)nm); vec_push(names,(void*)nm); }
        } else if(s->kind==N_EMPTYDECL){
            if(!name_in(seen,s->name)&&!name_in(params,s->name)){ vec_push(seen,(void*)s->name); vec_push(names,(void*)s->name); }
        } else if(s->kind==N_LETELSE){
            if(!name_in(seen,s->name)&&!name_in(params,s->name)){ vec_push(seen,(void*)s->name); vec_push(names,(void*)s->name); }
            collect_walk(s->body,s->nbody,names,seen,params);
        } else if(s->kind==N_FOR){
            if(!name_in(seen,s->name)&&!name_in(params,s->name)){ vec_push(seen,(void*)s->name); vec_push(names,(void*)s->name); }
            collect_walk(s->body,s->nbody,names,seen,params);
        } else if(s->kind==N_IF){
            if(s->name && !name_in(seen,s->name)&&!name_in(params,s->name)){ vec_push(seen,(void*)s->name); vec_push(names,(void*)s->name); }
            collect_walk(s->body,s->nbody,names,seen,params);
            if(s->has_else) collect_walk(s->els,s->nels,names,seen,params);
        } else if(s->kind==N_WHILE){
            if(s->name && !name_in(seen,s->name)&&!name_in(params,s->name)){ vec_push(seen,(void*)s->name); vec_push(names,(void*)s->name); }
            collect_walk(s->body,s->nbody,names,seen,params);
        } else if(s->kind==N_USELOCK){
            collect_walk(s->body,s->nbody,names,seen,params);
        }
    }
}

static char *op_cfn(const char *op){
    if(strcmp(op,"+")==0) return "cmm_add"; if(strcmp(op,"-")==0) return "cmm_sub";
    if(strcmp(op,"*")==0) return "cmm_mul"; if(strcmp(op,"/")==0) return "cmm_div";
    if(strcmp(op,"%")==0) return "cmm_mod"; if(strcmp(op,"==")==0) return "cmm_eq";
    if(strcmp(op,"!=")==0) return "cmm_ne"; if(strcmp(op,"<")==0) return "cmm_lt";
    if(strcmp(op,"<=")==0) return "cmm_le"; if(strcmp(op,">")==0) return "cmm_gt";
    if(strcmp(op,">=")==0) return "cmm_ge"; if(strcmp(op,"and")==0) return "cmm_and";
    if(strcmp(op,"or")==0) return "cmm_or"; return "cmm_add";
}
static char *join_list(char **parts,int n){
    Buf b={0}; for(int i=0;i<n;i++){ if(i) buf_add(&b,", "); buf_add(&b,parts[i]); }
    return b.p?b.p:xstrdup("");
}

static char *gen_expr(Node *e, Vec *setup);

static char *call_expr(Node *call, const char *recv_str, char **arg_strs, int narg, const char *self_tok){
    const char *kind=call->call_kind;
    if(strcmp(kind,"ctor")==0) return sfmt("%s_new()",cident(call->target_class));
    if(strcmp(kind,"self_method")==0){
        char **parts=(char**)xmalloc(sizeof(char*)*(size_t)(narg+1));
        parts[0]=(char*)self_tok; for(int i=0;i<narg;i++) parts[i+1]=arg_strs[i];
        return sfmt("%s_%s(%s)",cident(call->target_class),call->method,join_list(parts,narg+1));
    }
    if(strcmp(kind,"method")==0){
        char **parts=(char**)xmalloc(sizeof(char*)*(size_t)(narg+1));
        parts[0]=(char*)recv_str; for(int i=0;i<narg;i++) parts[i+1]=arg_strs[i];
        return sfmt("%s_%s(%s)",cident(call->target_class),call->method,join_list(parts,narg+1));
    }
    if(strcmp(kind,"static")==0){
        char **parts=(char**)xmalloc(sizeof(char*)*(size_t)(narg+1));
        parts[0]=sfmt("%s_new()",cident(call->target_class));
        for(int i=0;i<narg;i++) parts[i+1]=arg_strs[i];
        return sfmt("%s_%s(%s)",cident(call->target_class),call->method,join_list(parts,narg+1));
    }
    if(strcmp(kind,"native")==0){
        NSMethod *nm=ns_lookup(call->target_class,call->method);
        return sfmt("%s(%s)",nm->cfn,join_list(arg_strs,narg));
    }
    if(strcmp(kind,"value_method")==0){
        VMethod *vmth=vm_lookup(call->target_class,call->method);
        char **parts=(char**)xmalloc(sizeof(char*)*(size_t)(narg+1));
        parts[0]=(char*)recv_str; for(int i=0;i<narg;i++) parts[i+1]=arg_strs[i];
        return sfmt("%s(%s)",vmth->cfn,join_list(parts,narg+1));
    }
    die("internal: unknown call kind '%s'",kind); return NULL;
}

static char *render_call(Node *call, Vec *setup){
    const char *recv_str=NULL;
    if(strcmp(call->call_kind,"method")==0||strcmp(call->call_kind,"value_method")==0)
        recv_str=gen_expr(call->callee->a,setup);
    char **args=(char**)xmalloc(sizeof(char*)*(size_t)(call->nitems>0?call->nitems:1));
    for(int i=0;i<call->nitems;i++) args[i]=gen_expr(call->items[i],setup);
    return call_expr(call,recv_str,args,call->nitems,"self");
}

static char *gen_run(Node *e, Vec *setup){
    Node *call=e->a;
    const char *recv_str=NULL;
    if(strcmp(call->call_kind,"method")==0||strcmp(call->call_kind,"value_method")==0)
        recv_str=gen_expr(call->callee->a,setup);
    char **args=(char**)xmalloc(sizeof(char*)*(size_t)(call->nitems>0?call->nitems:1));
    for(int i=0;i<call->nitems;i++) args[i]=gen_expr(call->items[i],setup);

    int n=G_thunks.len;
    char *strct=sfmt("__Thunk%d",n);
    int is_self = strcmp(call->call_kind,"self_method")==0;
    const char *thunk_recv = recv_str?"th->recv":NULL;
    char **thunk_args=(char**)xmalloc(sizeof(char*)*(size_t)(call->nitems>0?call->nitems:1));
    for(int i=0;i<call->nitems;i++) thunk_args[i]=sfmt("th->a%d",i);

    char *body_call=call_expr(call,thunk_recv,thunk_args,call->nitems,"th->self");

    Buf sn={0};
    buf_add(&sn,"typedef struct {\n");
    if(recv_str) buf_add(&sn,"    CmmValue recv;\n");
    if(is_self)  buf_add(&sn,"    CmmValue self;\n");
    for(int i=0;i<call->nitems;i++) buf_addf(&sn,"    CmmValue a%d;\n",i);
    buf_add(&sn,"    CmmJob *job;\n");
    buf_addf(&sn,"} %s;\n",strct);
    buf_addf(&sn,"static void *__run%d(void *p) {\n",n);
    buf_add(&sn,"    cmm_thread_attach();\n");
    buf_addf(&sn,"    %s *th = (%s *)p;\n",strct,strct);
    buf_addf(&sn,"    th->job->result = %s;\n",body_call);
    buf_add(&sn,"    return (void *)0;\n");
    buf_add(&sn,"}");
    vec_push(&G_thunks,sn.p);

    char *thv=new_tmp("__th"); char *jbv=new_tmp("__jb");
    vec_push(setup,sfmt("%s *%s = (%s *)cmm_alloc(sizeof(%s));",strct,thv,strct,strct));
    if(recv_str) vec_push(setup,sfmt("%s->recv = %s;",thv,recv_str));
    if(is_self)  vec_push(setup,sfmt("%s->self = self;",thv));
    for(int i=0;i<call->nitems;i++) vec_push(setup,sfmt("%s->a%d = %s;",thv,i,args[i]));
    vec_push(setup,sfmt("CmmJob *%s = cmm_job_new();",jbv));
    vec_push(setup,sfmt("%s->job = %s;",thv,jbv));
    vec_push(setup,sfmt("cmm_thread_start(%s, __run%d, %s);",jbv,n,thv));
    return sfmt("cmm_job_value(%s)",jbv);
}

static char *gen_expr(Node *e, Vec *setup){
    switch(e->kind){
    case N_INT:    return sfmt("cmm_int(%s)",e->sval);
    case N_FLOAT:  return sfmt("cmm_float(%s)",e->sval);
    case N_STRING: return sfmt("cmm_str(%s)",cstring(e->sval));
    case N_BOOL:   return sfmt("cmm_bool(%d)",e->bval?1:0);
    case N_NAME:   return cident(e->name);
    case N_CLASSVARREF: return sfmt("self.obj->fields[%d]",mod_var_index(G_cur_class,e->name));
    case N_LISTLIT: {
        char *tmp=new_tmp("__list");
        vec_push(setup,sfmt("CmmValue %s = cmm_new_list();",tmp));
        for(int i=0;i<e->nitems;i++){ char *v=gen_expr(e->items[i],setup); vec_push(setup,sfmt("cmm_list_add(%s, %s);",tmp,v)); }
        return tmp;
    }
    case N_DICTLIT: {
        char *tmp=new_tmp("__dict");
        vec_push(setup,sfmt("CmmValue %s = cmm_new_dict();",tmp));
        for(int i=0;i<e->nitems;i++){ char *k=gen_expr(e->items[i],setup); char *v=gen_expr(e->items2[i],setup);
            vec_push(setup,sfmt("cmm_dict_set(%s, %s, %s);",tmp,k,v)); }
        return tmp;
    }
    case N_BINARY: {
        char *l=gen_expr(e->a,setup); char *r=gen_expr(e->b,setup);
        /* and/or short-circuit: the right operand is only evaluated when needed
           (so `i < xs.length() and xs.get(i) == 1` is a safe guard). */
        if(strcmp(e->op,"and")==0) return sfmt("cmm_bool(cmm_truthy(%s) && cmm_truthy(%s))",l,r);
        if(strcmp(e->op,"or")==0)  return sfmt("cmm_bool(cmm_truthy(%s) || cmm_truthy(%s))",l,r);
        return sfmt("%s(%s, %s)",op_cfn(e->op),l,r);
    }
    case N_UNARY: { char *v=gen_expr(e->a,setup); return strcmp(e->op,"not")==0?sfmt("cmm_not(%s)",v):sfmt("cmm_neg(%s)",v); }
    case N_EMPTYCHECK: { char *v=gen_expr(e->a,setup); return sfmt("cmm_bool(cmm_is_empty(%s))",v); }
    case N_INDEX: {
        char *t=gen_expr(e->a,setup); char *i=gen_expr(e->b,setup);
        /* A statically-known List target indexes like Rust/Swift: out-of-
           range traps rather than returning the absent value. Dict/Data/
           String indexing (and any dynamically-typed Data target) stay on
           the lenient path. */
        if(e->a->type && strcmp(e->a->type->name,"List")==0) return sfmt("cmm_list_get_checked(%s, %s)",t,i);
        return sfmt("cmm_index_get(%s, %s)",t,i);
    }
    case N_MEMBER: { char *t=gen_expr(e->a,setup); return sfmt("cmm_data_get(%s, cmm_str(%s))",t,cstring(e->name)); }
    case N_CALL: return render_call(e,setup);
    case N_RUN:  return gen_run(e,setup);
    case N_WAIT: { char *j=gen_expr(e->a,setup); return sfmt("cmm_job_wait(%s)",j); }
    default: die("internal: codegen expr kind %d",e->kind); return NULL;
    }
}

static void emit_setup(Buf *out,const char *pad,Vec *setup){
    for(int i=0;i<setup->len;i++) buf_addf(out,"%s%s\n",pad,(char*)setup->data[i]);
}
static void gen_stmt(Node *s, Buf *out, int ind);

static void emit_unlocks(Buf *out,const char *pad){
    for(int i=G_lockstack.len-1;i>=0;i--){ Lock *lk=(Lock*)G_lockstack.data[i];
        buf_addf(out,"%scmm_object_unlock(self.obj, %s, %d);\n",pad,lk->lk,lk->count); }
}

static void gen_block(Node **stmts,int n,Buf *out,int ind){ for(int i=0;i<n;i++) gen_stmt(stmts[i],out,ind); }

static void gen_stmt(Node *s, Buf *out, int ind){
    char *pad=pads(ind);
    if(g_debug && G_cur_class && s->line>0)
        buf_addf(out,"#line %d \"%s.cmm\"\n", s->line, G_cur_class->classname);
    switch(s->kind){
    case N_ASSIGN: {
        Vec setup={0}; char *val=gen_expr(s->b,&setup); emit_setup(out,pad,&setup);
        Node *tgt=s->a;
        if(tgt->kind==N_NAME) buf_addf(out,"%s%s = %s;\n",pad,cident(tgt->name),val);
        else if(tgt->kind==N_CLASSVARREF) buf_addf(out,"%scmm_field_set(self, %d, %s);\n",pad,mod_var_index(G_cur_class,tgt->name),val);
        else if(tgt->kind==N_INDEX){
            Vec is={0}; char *cont=gen_expr(tgt->a,&is); char *idx=gen_expr(tgt->b,&is); emit_setup(out,pad,&is);
            buf_addf(out,"%scmm_index_set(%s, %s, %s);\n",pad,cont,idx,val);
        }
        break;
    }
    case N_EMPTYDECL: buf_addf(out,"%s%s = %s;\n",pad,cident(s->name),typed_empty(s->tref)); break;
    case N_LETELSE: {
        /* Runtime is already a dynamically-tagged CmmValue with an
           is-absent state (cmm_is_empty/cmm_empty), so T? needs no separate
           representation: evaluate once, branch on absence, bind on the
           surviving path. */
        Vec setup={0}; char *v=gen_expr(s->a,&setup); emit_setup(out,pad,&setup);
        char *tmp=new_tmp("__opt");
        buf_addf(out,"%sCmmValue %s = %s;\n",pad,tmp,v);
        buf_addf(out,"%sif (cmm_is_empty(%s)) {\n",pad,tmp);
        gen_block(s->body,s->nbody,out,ind+1);
        buf_addf(out,"%s}\n",pad);
        buf_addf(out,"%s%s = %s;\n",pad,cident(s->name),tmp);
        break;
    }
    case N_INCDEC: {
        Vec setup={0}; char *ref=gen_expr(s->a,&setup); emit_setup(out,pad,&setup);
        const char *op = strcmp(s->op,"++")==0?"cmm_add":"cmm_sub";
        if(s->a->kind==N_CLASSVARREF){ int idx=mod_var_index(G_cur_class,s->a->name);
            buf_addf(out,"%scmm_field_set(self, %d, %s(self.obj->fields[%d], cmm_int(1)));\n",pad,idx,op,idx);
        } else buf_addf(out,"%s%s = %s(%s, cmm_int(1));\n",pad,ref,op,ref);
        break;
    }
    case N_EXPRSTMT: { Vec setup={0}; char *ex=gen_expr(s->a,&setup); emit_setup(out,pad,&setup); buf_addf(out,"%s(void)(%s);\n",pad,ex); break; }
    case N_RETURN: {
        if(s->a==NULL){ emit_unlocks(out,pad); buf_addf(out,"%sreturn cmm_frame_leave(cmm_empty());\n",pad); break; }
        Vec setup={0}; char *v=gen_expr(s->a,&setup); emit_setup(out,pad,&setup);
        char *rv=new_tmp("__ret");
        buf_addf(out,"%sCmmValue %s = %s;\n",pad,rv,v);
        emit_unlocks(out,pad);
        buf_addf(out,"%sreturn cmm_frame_leave(%s);\n",pad,rv);
        break;
    }
    case N_IF: {
        Vec setup={0}; char *cond=gen_expr(s->a,&setup); emit_setup(out,pad,&setup);
        if(s->name){
            char *tmp=new_tmp("__opt");
            char *inner=pads(ind+1);
            buf_addf(out,"%sCmmValue %s = %s;\n",pad,tmp,cond);
            buf_addf(out,"%sif (!cmm_is_empty(%s)) {\n",pad,tmp);
            buf_addf(out,"%s%s = %s;\n",inner,cident(s->name),tmp);
            gen_block(s->body,s->nbody,out,ind+1);
            if(s->has_else){ buf_addf(out,"%s} else {\n",pad); gen_block(s->els,s->nels,out,ind+1); }
            buf_addf(out,"%s}\n",pad);
            break;
        }
        buf_addf(out,"%sif (cmm_truthy(%s)) {\n",pad,cond);
        gen_block(s->body,s->nbody,out,ind+1);
        if(s->has_else){ buf_addf(out,"%s} else {\n",pad); gen_block(s->els,s->nels,out,ind+1); }
        buf_addf(out,"%s}\n",pad);
        break;
    }
    case N_WHILE: {
        buf_addf(out,"%sfor (;;) {\n",pad);
        Vec setup={0}; char *cond=gen_expr(s->a,&setup);
        char *inner=pads(ind+1);
        emit_setup(out,inner,&setup);
        if(s->name){
            char *tmp=new_tmp("__opt");
            buf_addf(out,"%sCmmValue %s = %s;\n",inner,tmp,cond);
            buf_addf(out,"%sif (cmm_is_empty(%s)) break;\n",inner,tmp);
            buf_addf(out,"%s%s = %s;\n",inner,cident(s->name),tmp);
        } else {
            buf_addf(out,"%sif (!cmm_truthy(%s)) break;\n",inner,cond);
        }
        gen_block(s->body,s->nbody,out,ind+1);
        buf_addf(out,"%s}\n",pad);
        break;
    }
    case N_FOR: {
        Vec setup={0}; char *it=gen_expr(s->a,&setup); emit_setup(out,pad,&setup);
        char *itv=new_tmp("__it"); char *nv=new_tmp("__n"); char *iv=new_tmp("__i");
        buf_addf(out,"%sCmmValue %s = %s;\n",pad,itv,it);
        buf_addf(out,"%ssize_t %s = cmm_iter_count(%s);\n",pad,nv,itv);
        buf_addf(out,"%sfor (size_t %s = 0; %s < %s; %s++) {\n",pad,iv,iv,nv,iv);
        char *inner=pads(ind+1);
        buf_addf(out,"%s%s = cmm_iter_at(%s, %s);\n",inner,cident(s->name),itv,iv);
        gen_block(s->body,s->nbody,out,ind+1);
        buf_addf(out,"%s}\n",pad);
        break;
    }
    case N_USELOCK: {
        /* sort field indices ascending */
        int k=s->nsvars; int *idxs=(int*)xmalloc(sizeof(int)*(size_t)(k>0?k:1));
        for(int i=0;i<k;i++) idxs[i]=mod_var_index(G_cur_class,s->svars[i]);
        for(int a=0;a<k;a++) for(int b=a+1;b<k;b++) if(idxs[b]<idxs[a]){ int t=idxs[a];idxs[a]=idxs[b];idxs[b]=t; }
        char *lk=new_tmp("__lk");
        buf_addf(out,"%s{\n",pad);
        char *inner=pads(ind+1);
        Buf arr={0}; for(int i=0;i<k;i++){ if(i) buf_add(&arr,", "); buf_addf(&arr,"%d",idxs[i]); }
        buf_addf(out,"%sint %s[] = { %s };\n",inner,lk,arr.p?arr.p:"");
        buf_addf(out,"%scmm_object_lock(self.obj, %s, %d);\n",inner,lk,k);
        Lock *L=(Lock*)xmalloc(sizeof(Lock)); L->lk=lk; L->count=k; vec_push(&G_lockstack,L);
        gen_block(s->body,s->nbody,out,ind+1);
        G_lockstack.len--;
        buf_addf(out,"%scmm_object_unlock(self.obj, %s, %d);\n",inner,lk,k);
        buf_addf(out,"%s}\n",pad);
        break;
    }
    default: die("internal: codegen stmt kind %d",s->kind);
    }
}

static char *gen_function(Module *m, Function *fn){
    G_cur_class=m; G_lockstack.len=0;
    Buf out={0};
    buf_addf(&out,"%s {\n",proto(m,fn));
    buf_add(&out,"    cmm_frame_enter();\n");
    Vec names={0}, seen={0}, params={0};
    for(int i=0;i<fn->nparams;i++) vec_push(&params,(void*)fn->params[i]->name);
    collect_walk(fn->body,fn->nbody,&names,&seen,&params);
    for(int i=0;i<names.len;i++) buf_addf(&out,"    CmmValue %s = cmm_empty();\n",cident((char*)names.data[i]));
    gen_block(fn->body,fn->nbody,&out,1);
    buf_add(&out,"    return cmm_frame_leave(cmm_empty());\n}");
    return out.p;
}

static char *codegen_generate(const char *entry){
    Buf out={0};
    G_classes=(Module**)g_program.data; G_nclasses=g_program.len;
    G_thunks.len=0; G_tmp=0; G_lockstack.len=0;

    emit(&out,"/* Generated by cmm. Do not edit. */");
    emit(&out,"#include \"cmm_runtime.h\"");
    emit(&out,"");
    for(int i=0;i<G_nclasses;i++) buf_addf(&out,"#define CLASS_%s %d\n",cident(G_classes[i]->classname),G_classid(G_classes[i]->classname));
    emit(&out,"");
    for(int i=0;i<G_nclasses;i++){
        Module *m=G_classes[i];
        buf_addf(&out,"static CmmValue %s_new(void);\n",cident(m->classname));
        for(int j=0;j<m->nfuncs;j++) buf_addf(&out,"%s;\n",proto(m,m->funcs[j]));
    }
    emit(&out,"");

    Vec bodies={0};
    for(int i=0;i<G_nclasses;i++){
        Module *m=G_classes[i];
        vec_push(&bodies,gen_constructor(m));
        for(int j=0;j<m->nfuncs;j++) vec_push(&bodies,gen_function(m,m->funcs[j]));
    }
    for(int i=0;i<G_thunks.len;i++) emit(&out,(char*)G_thunks.data[i]);
    if(G_thunks.len) emit(&out,"");
    for(int i=0;i<bodies.len;i++){ emit(&out,(char*)bodies.data[i]); emit(&out,""); }

    /* main */
    char *cls=cident(entry);
    emit(&out,"int main(int argc, char **argv) {");
    emit(&out,"    cmm_set_args(argc, argv);");
    emit(&out,"    cmm_init();");
    buf_addf(&out,"    CmmValue __entry = %s_new();\n",cls);
    Module *em=find_class(entry); int has_main=0;
    for(int j=0;j<em->nfuncs;j++) if(strcmp(em->funcs[j]->name,"main")==0) has_main=1;
    if(has_main) buf_addf(&out,"    %s_main(__entry);\n",cls);
    emit(&out,"    return 0;");
    emit(&out,"}");
    return out.p;
}

/* ===================================================================== */
/* Driver: imports, backend C compiler, build                           */
/* ===================================================================== */
#include <sys/stat.h>
#include <signal.h>
#ifdef _WIN32
  #include <windows.h>
  #include <direct.h>
#else
  #include <unistd.h>
  #include <sys/wait.h>
#endif

static char *read_file(const char *path){
    FILE *f=fopen(path,"rb"); if(!f) return NULL;
    fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
    if(n<0){ fclose(f); return NULL; }
    char *buf=(char*)xmalloc((size_t)n+1);
    size_t rd=fread(buf,1,(size_t)n,f); fclose(f);
    buf[rd]=0; return buf;
}
static int file_exists(const char *path){ FILE *f=fopen(path,"rb"); if(f){fclose(f);return 1;} return 0; }
static void write_file(const char *path,const char *data,size_t n){
    FILE *f=fopen(path,"wb"); if(!f) die("cannot write %s",path);
    fwrite(data,1,n,f); fclose(f);
}

static int is_sep(char c){ return c=='/'||c=='\\'; }
static char *path_dirname(const char *p){
    int last=-1; for(int i=0;p[i];i++) if(is_sep(p[i])) last=i;
    if(last<0) return xstrdup(".");
    if(last==0) return xstrdup("/");
    return xstrndup(p,(size_t)last);
}
static const char *path_basename(const char *p){
    const char *b=p; for(const char *q=p;*q;q++) if(is_sep(*q)) b=q+1; return b;
}
static char *base_noext(const char *p){
    const char *b=path_basename(p);
    const char *dot=NULL; for(const char *q=b;*q;q++) if(*q=='.') dot=q;
    if(!dot) return xstrdup(b);
    return xstrndup(b,(size_t)(dot-b));
}
static char *strip_ext(const char *p){
    const char *b=path_basename(p); const char *dot=NULL;
    for(const char *q=b;*q;q++) if(*q=='.') dot=q;
    if(!dot) return xstrdup(p);
    return xstrndup(p,(size_t)(dot-p));
}
static char *path_join(const char *a,const char *b){
    size_t n=strlen(a); if(n&&is_sep(a[n-1])) return sfmt("%s%s",a,b);
    return sfmt("%s%c%s",a,PATHSEP,b);
}
static char *abspath(const char *p){
#ifdef _WIN32
    char buf[4096]; if(_fullpath(buf,p,sizeof buf)) return xstrdup(buf); return xstrdup(p);
#else
    char buf[4096]; if(realpath(p,buf)) return xstrdup(buf);
    /* file may not exist yet: fall back to cwd join */
    if(p[0]=='/') return xstrdup(p);
    char cwd[4096]; if(getcwd(cwd,sizeof cwd)) return path_join(cwd,p);
    return xstrdup(p);
#endif
}

/* ---- import resolution ---- */
static char *g_self_dir=NULL;    /* set in main(); dir of the cmm executable */
static char *g_self_exe=NULL;    /* set in main(); full path to this executable */

/* Look for Name.cmm directly inside dir, then -- as a fallback -- inside
   dir/Name/ (a directory named after the class containing its file). Same
   two-shape rule used everywhere a directory is searched for a class, so
   e.g. a library repo can either ship Name.cmm at its root or nested one
   level down in a folder of the same name. */
static char *try_dir(const char *dir, const char *name){
    char *fname=sfmt("%s.cmm",name);
    char *cand=path_join(dir,fname);
    if(file_exists(cand)) return cand;
    cand=path_join(path_join(dir,name),fname);
    if(file_exists(cand)) return cand;
    return NULL;
}

/* Find Name.cmm for a bare `use Name;`. Checked in order: next to the file
   that has the `use` statement, that file's own libs/Name/, $CMMC_PATH (an
   escape hatch for unusual layouts -- not needed for the common case), then
   the bundled stdlib. NULL if none. */
static char *resolve_use(const char *name, const char *file_dir){
    char *cand=try_dir(file_dir,name); if(cand) return cand;
    cand=try_dir(path_join(file_dir,"libs"),name); if(cand) return cand;
    const char *envp=getenv("CMMC_PATH");
    if(envp && *envp){
        char *dup=xstrdup(envp);
#ifdef _WIN32
        const char *seps=";";
#else
        const char *seps=":";
#endif
        for(char *tok=strtok(dup,seps); tok; tok=strtok(NULL,seps)){
            cand=try_dir(tok,name); if(cand) return cand;
        }
    }
    if(g_self_dir){
        cand=try_dir(path_join(g_self_dir,"stdlib"),name); if(cand) return cand;
        cand=try_dir(path_join(path_dirname(g_self_dir),"stdlib"),name); if(cand) return cand;
    }
    return NULL;
}

/* Find Name.cmm for a path-based `use "rel";` (rel is not http(s)://). rel is
   resolved relative to file_dir; its own last segment is the class name.
   Tried as a direct file first (rel.cmm), then as a directory of the same
   name as that last segment (rel/Name.cmm) -- the same file-then-directory
   fallback as try_dir, just rooted at an explicit path instead of a bare
   name. NULL if neither exists. */
static char *resolve_use_path(const char *rel, const char *file_dir){
    char *base=path_join(file_dir,rel);
    char *direct=sfmt("%s.cmm",base);
    if(file_exists(direct)) return direct;
    const char *name=path_basename(rel);
    char *idx=path_join(base,sfmt("%s.cmm",name));
    if(file_exists(idx)) return idx;
    return NULL;
}

/* ===================================================================== */
/* Remote `use "https://github.com/...";` -- fetch, cache, version, verify */
/* ===================================================================== */
/* forward decls: defined later in this file, needed earlier here */
static char *cache_root(void);
static void mkdir_p(const char *path);
static char *find_zig(void);
static int run_cmd(const char *cmd,int quiet);

/* ---- sha256 (self-contained; adapted from runtime/cmm_runtime.c's
   cx_sha256), for the optional "#hash" integrity check. ---- */
static void net_sha256(const unsigned char *m, size_t len, unsigned char out[32]){
    static const uint32_t K[64]={
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
    uint32_t h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    size_t total=len; unsigned char blk[64]; size_t i=0;
    #define NROR(x,n) (((x)>>(n))|((x)<<(32-(n))))
    while(1){
        size_t chunk = (len-i>=64)?64:(len-i);
        if(chunk==64){ memcpy(blk,m+i,64); i+=64; }
        else {
            memcpy(blk,m+i,chunk); blk[chunk]=0x80; memset(blk+chunk+1,0,64-chunk-1);
            if(chunk>=56){
                uint32_t w[64]; for(int t=0;t<16;t++) w[t]=(blk[t*4]<<24)|(blk[t*4+1]<<16)|(blk[t*4+2]<<8)|blk[t*4+3];
                for(int t=16;t<64;t++){ uint32_t s0=NROR(w[t-15],7)^NROR(w[t-15],18)^(w[t-15]>>3), s1=NROR(w[t-2],17)^NROR(w[t-2],19)^(w[t-2]>>10); w[t]=w[t-16]+s0+w[t-7]+s1; }
                uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
                for(int t=0;t<64;t++){ uint32_t S1=NROR(e,6)^NROR(e,11)^NROR(e,25),ch=(e&f)^((~e)&g),t1=hh+S1+ch+K[t]+w[t],S0=NROR(a,2)^NROR(a,13)^NROR(a,22),mj=(a&b)^(a&c)^(b&c),t2=S0+mj; hh=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2; }
                h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
                memset(blk,0,64);
            }
            uint64_t bits=(uint64_t)total*8;
            for(int t=0;t<8;t++) blk[63-t]=(unsigned char)(bits>>(t*8));
            i=len+1;
        }
        uint32_t w[64]; for(int t=0;t<16;t++) w[t]=(blk[t*4]<<24)|(blk[t*4+1]<<16)|(blk[t*4+2]<<8)|blk[t*4+3];
        for(int t=16;t<64;t++){ uint32_t s0=NROR(w[t-15],7)^NROR(w[t-15],18)^(w[t-15]>>3), s1=NROR(w[t-2],17)^NROR(w[t-2],19)^(w[t-2]>>10); w[t]=w[t-16]+s0+w[t-7]+s1; }
        uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for(int t=0;t<64;t++){ uint32_t S1=NROR(e,6)^NROR(e,11)^NROR(e,25),ch=(e&f)^((~e)&g),t1=hh+S1+ch+K[t]+w[t],S0=NROR(a,2)^NROR(a,13)^NROR(a,22),mj=(a&b)^(a&c)^(b&c),t2=S0+mj; hh=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2; }
        h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
        if(i>len) break;
    }
    #undef NROR
    for(int t=0;t<8;t++){ out[t*4]=h[t]>>24; out[t*4+1]=h[t]>>16; out[t*4+2]=h[t]>>8; out[t*4+3]=h[t]; }
}
static void net_sha256_hex(const unsigned char *d, size_t n, char out[65]){
    unsigned char h[32]; net_sha256(d,n,h);
    static const char hx[]="0123456789abcdef";
    for(int i=0;i<32;i++){ out[i*2]=hx[(h[i]>>4)&0xF]; out[i*2+1]=hx[h[i]&0xF]; }
    out[64]=0;
}
static int hex_prefix_eq(const char *full,const char *prefix){
    size_t n=strlen(prefix); if(n==0||n>64) return 0;
    for(size_t i=0;i<n;i++){
        char a=(char)tolower((unsigned char)full[i]), b=(char)tolower((unsigned char)prefix[i]);
        if(a!=b) return 0;
    }
    return 1;
}

/* Binary-safe file read (pkt-line data can contain embedded NULs, unlike
   read_file() which NUL-terminates and is meant for text source files). */
static char *read_file_len(const char *path, size_t *outlen){
    FILE *f=fopen(path,"rb"); if(!f) return NULL;
    fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
    if(n<0){ fclose(f); return NULL; }
    char *buf=(char*)xmalloc((size_t)n+1);
    size_t rd=fread(buf,1,(size_t)n,f); fclose(f);
    buf[rd]=0; if(outlen) *outlen=rd; return buf;
}

/* Run a command and capture its stdout (for the fetch helper's "fetchzip",
   which prints the resolved class-file path on success). Text data only --
   NOT used for the binary-ish pkt-line response (see read_file_len instead,
   fed by the file-writing "get" command, to avoid pipe text-mode surprises
   on Windows). */
static char *capture_cmd(const char *cmd){
    FILE *p;
#ifdef _WIN32
    /* Same cmd.exe quote-stripping issue run_cmd() works around: a command
       that both starts and ends with '"' has that outer pair stripped by
       cmd.exe, corrupting it. Wrap it in one more quote pair so cmd strips
       ours instead of the real ones. */
    char *wrapped=sfmt("\"%s\"",cmd);
    p=_popen(wrapped,"r");
#else
    p=popen(cmd,"r");
#endif
    if(!p) return xstrdup("");
    Buf b={0}; char chunk[4096]; size_t r;
    while((r=fread(chunk,1,sizeof chunk,p))>0) buf_addn(&b,chunk,r);
#ifdef _WIN32
    _pclose(p);
#else
    pclose(p);
#endif
    return b.p?b.p:xstrdup("");
}

/* ---- tiny embedded cmm helper program: does the actual network fetch and
   zip-unwrap via the SAME Http.get / Zip.unzip / File.* natives a compiled
   cmm program already has, instead of re-implementing TLS/HTTP/DEFLATE in
   this file. Built once, cached (see ensure_fetcher_bin). ---- */
static const char *CMM_FETCHER_SRC =
"class CmmFetch;\n"
"\n"
"fn q(s: String) -> String {\n"
"    r = \"\\\"\" + (s + \"\\\"\");\n"
"    return r;\n"
"}\n"
"\n"
"// Resolve <dest>/<cls>.cmm directly, or <dest>/<cls>/<cls>.cmm, or -- for\n"
"// zip archives that unpack into a single arbitrarily-named wrapper folder\n"
"// (e.g. GitHub's codeload \"repo-ref/\" prefix) -- <dest>/<wrapper>/<cls>.cmm.\n"
"// Returns \"\" if none of those exist.\n"
"fn resolveClass(dest: String, cls: String) -> String {\n"
"    direct = dest + (\"/\" + (cls + \".cmm\"));\n"
"    there = File.exists(direct);\n"
"    if (there) {\n"
"        return direct;\n"
"    }\n"
"    sameName = dest + (\"/\" + (cls + (\"/\" + (cls + \".cmm\"))));\n"
"    there2 = File.exists(sameName);\n"
"    if (there2) {\n"
"        return sameName;\n"
"    }\n"
"    os = Sys.os();\n"
"    listCmd = \"ls \" + q(dest);\n"
"    if (os == \"windows\") {\n"
"        listCmd = \"cmd /c dir /b \" + q(dest);\n"
"    }\n"
"    out = Sys.exec(listCmd);\n"
"    trimmed = out.trim();\n"
"    lines = trimmed.split(\"\\n\");\n"
"    // Pick the first entry that isn't a dotfile (skips markers like\n"
"    // .cmm-hash-declined that live alongside the real wrapper folder).\n"
"    for line in lines {\n"
"        sub = line.trim();\n"
"        slen = sub.length();\n"
"        if (slen > 0) {\n"
"            isDot = sub.startsWith(\".\");\n"
"            if (not isDot) {\n"
"                cand = dest + (\"/\" + (sub + (\"/\" + (cls + \".cmm\"))));\n"
"                ok2 = File.exists(cand);\n"
"                if (ok2) {\n"
"                    return cand;\n"
"                }\n"
"            }\n"
"        }\n"
"    }\n"
"    return \"\";\n"
"}\n"
"\n"
"fn main() {\n"
"    args = Sys.args();\n"
"    cmd = args.get(1);\n"
"    if (cmd == \"get\") {\n"
"        url = args.get(2);\n"
"        outfile = args.get(3);\n"
"        body = Http.get(url);\n"
"        File.write(outfile, body);\n"
"        Sys.exit(0);\n"
"    }\n"
"    if (cmd == \"resolve\") {\n"
"        dest = args.get(2);\n"
"        cls = args.get(3);\n"
"        found = resolveClass(dest, cls);\n"
"        flen = found.length();\n"
"        if (flen > 0) {\n"
"            Console.println(found);\n"
"            Sys.exit(0);\n"
"        }\n"
"        Sys.exit(5);\n"
"    }\n"
"    if (cmd == \"fetchzip\") {\n"
"        url = args.get(2);\n"
"        dest = args.get(3);\n"
"        cls = args.get(4);\n"
"        zipfile = dest + \".zip\";\n"
"        body = Http.get(url);\n"
"        blen = body.length();\n"
"        if (blen == 0) {\n"
"            Sys.exit(3);\n"
"        }\n"
"        File.write(zipfile, body);\n"
"        n = Zip.unzip(zipfile, dest);\n"
"        File.delete(zipfile);\n"
"        if (n < 0) {\n"
"            Sys.exit(4);\n"
"        }\n"
"        found = resolveClass(dest, cls);\n"
"        flen = found.length();\n"
"        if (flen > 0) {\n"
"            Console.println(found);\n"
"            Sys.exit(0);\n"
"        }\n"
"        Sys.exit(5);\n"
"    }\n"
"    Sys.exit(2);\n"
"}\n";

/* Build (once, cached under cache_root()/netfetch/<version>/) the fetch
   helper. Returns its binary path, or NULL (and prints why) on failure. */
static char *ensure_fetcher_bin(int verbose){
    char *dir=sfmt("%s%cnetfetch%c%s",cache_root(),PATHSEP,PATHSEP,CMMC_VERSION);
    mkdir_p(dir);
    char *bin=path_join(dir,sfmt("CmmFetch%s",EXESUF));
    if(file_exists(bin)) return bin;
    char *src=path_join(dir,"CmmFetch.cmm");
    write_file(src,CMM_FETCHER_SRC,strlen(CMM_FETCHER_SRC));
    /* CmmFetch.cmm is cmm source, not C -- build it the same way any .cmm
       program is built: re-invoke this compiler on itself, not zig cc
       directly (which would just hand the .cmm file straight to the linker,
       since it doesn't recognize the extension as C source). */
    const char *self = g_self_exe ? g_self_exe : "cmm";
    char *cmd=sfmt("\"%s\" build \"%s\" -o \"%s\"",self,src,bin);
    if(verbose) printf("  building network fetch helper (one-time): %s\n",cmd);
    int rc=run_cmd(cmd,!verbose);
    if(rc!=0 || !file_exists(bin)){
        fprintf(stderr,"error: could not build the network fetch helper\n");
        return NULL;
    }
    return bin;
}
static int fetcher_get(const char *fetcher,const char *url,const char *outfile){
    char *cmd=sfmt("\"%s\" get \"%s\" \"%s\"",fetcher,url,outfile);
    int rc=run_cmd(cmd,1);
    return rc==0 && file_exists(outfile);
}
/* Runs "<fetcher> fetchzip <url> <dest> <cls>"; returns the resolved class
   file's path (malloc'd), or NULL on failure. */
static char *fetcher_fetchzip(const char *fetcher,const char *url,const char *dest,const char *cls){
    char *cmd=sfmt("\"%s\" fetchzip \"%s\" \"%s\" \"%s\"",fetcher,url,dest,cls);
    char *out=capture_cmd(cmd);
    size_t n=strlen(out); while(n>0 && (out[n-1]=='\n'||out[n-1]=='\r')) out[--n]=0;
    if(n==0) return NULL;
    return out;
}
/* Runs "<fetcher> resolve <dest> <cls>" -- the same direct/same-name-dir/
   wrapper-unwrap resolution fetchzip uses, but against an already-cached
   dest with no network access. Returns the resolved path, or NULL if dest
   isn't cached yet (or doesn't contain cls). Using the helper here too
   (rather than a plain-C try_dir) keeps this in sync with fetchzip's
   arbitrary-wrapper-folder unwrap, which try_dir doesn't know about. */
static char *fetcher_resolve(const char *fetcher,const char *dest,const char *cls){
    char *cmd=sfmt("\"%s\" resolve \"%s\" \"%s\"",fetcher,dest,cls);
    char *out=capture_cmd(cmd);
    size_t n=strlen(out); while(n>0 && (out[n-1]=='\n'||out[n-1]=='\r')) out[--n]=0;
    if(n==0) return NULL;
    return out;
}

/* ---- git smart-HTTP "info/refs" (pkt-line) parsing -- no git binary
   needed, just an ordinary HTTPS GET via the fetch helper above. The
   advertisement's FIRST ref is always HEAD's own resolved commit, a git
   protocol guarantee independent of what the default branch is named, so
   there's no need to guess "main" vs "master" vs anything else. ---- */
typedef struct { char *sha; char *name; } RefEntry;

static void parse_info_refs(const char *buf, size_t len, Vec *refs){
    size_t i=0;
    while(i+4<=len){
        char lenhex[5]={buf[i],buf[i+1],buf[i+2],buf[i+3],0};
        long plen=strtol(lenhex,NULL,16);
        if(plen==0){ i+=4; continue; }               /* flush-pkt */
        if(plen<4 || i+(size_t)plen>len) break;       /* malformed; stop */
        const char *content=buf+i+4; size_t clen=(size_t)plen-4;
        i+=(size_t)plen;
        if(clen==0 || content[0]=='#') continue;      /* "# service=..." */
        if(clen<41 || content[40]!=' ') continue;      /* not "<sha> name..." */
        char *sha=xstrndup(content,40);
        const char *namestart=content+41; size_t namelen=clen-41;
        size_t j=0; while(j<namelen && namestart[j]!=0 && namestart[j]!='\n') j++;
        char *name=xstrndup(namestart,j);
        RefEntry *e=(RefEntry*)xmalloc(sizeof(RefEntry)); e->sha=sha; e->name=name;
        vec_push(refs,e);
    }
}
/* Distinct tag names (strips "refs/tags/" and any annotated-tag "^{}" peel
   suffix), in discovery order, deduped. */
static void refs_tag_names(Vec *refs, Vec *tags){
    for(int i=0;i<refs->len;i++){
        RefEntry *e=(RefEntry*)refs->data[i];
        if(strncmp(e->name,"refs/tags/",10)!=0) continue;
        char *tag=xstrdup(e->name+10);
        size_t tl=strlen(tag);
        if(tl>3 && strcmp(tag+tl-3,"^{}")==0) tag[tl-3]=0;
        int dup=0; for(int k=0;k<tags->len;k++) if(strcmp((char*)tags->data[k],tag)==0){dup=1;break;}
        if(!dup) vec_push(tags,tag);
    }
}

/* ---- version parsing/comparison for @v1 / @v1.2 / @v1.2.3-style refs ---- */
/* Parses a tag's leading numeric dotted version (optional leading v/V) into
   out[0..n-1] (major, minor, patch, ...); returns how many components were
   found. "v1" -> 1 component, "v1.2.3" -> 3, "not-a-version" -> 0. */
static int parse_version(const char *tag, long *out, int outcap){
    const char *p=tag;
    if(*p=='v'||*p=='V') p++;
    int n=0;
    while(n<outcap){
        char *end; long v=strtol(p,&end,10);
        if(end==p) break;
        out[n++]=v; p=end;
        if(*p!='.') break;
        p++;
    }
    return n;
}
static int cmp_version(const char *a,const char *b){
    long va[8],vb[8]; int na=parse_version(a,va,8), nb=parse_version(b,vb,8);
    int n=na<nb?na:nb;
    for(int i=0;i<n;i++){ if(va[i]!=vb[i]) return va[i]<vb[i]?-1:1; }
    if(na!=nb) return na<nb?-1:1;
    return 0;
}
/* Highest tag whose parsed version matches `prefix`'s own components
   exactly (prefix "v1.2" matches "v1.2.7" but not "v1.3.0"); tags that
   don't parse as versions are ignored. NULL if nothing matches. */
static char *latest_matching(Vec *tags, const char *prefix){
    long pv[8]; int pn=parse_version(prefix,pv,8);
    if(pn==0) return NULL;
    char *best=NULL;
    for(int i=0;i<tags->len;i++){
        char *t=(char*)tags->data[i];
        long tv[8]; int tn=parse_version(t,tv,8);
        if(tn<pn) continue;
        int match=1; for(int k=0;k<pn;k++) if(tv[k]!=pv[k]){match=0;break;}
        if(!match) continue;
        if(!best || cmp_version(t,best)>0) best=t;
    }
    return best;
}
/* Highest tag overall, by parsed version (non-version tags ignored). */
static char *latest_tag(Vec *tags){
    char *best=NULL;
    for(int i=0;i<tags->len;i++){
        char *t=(char*)tags->data[i];
        long tv[8]; if(parse_version(t,tv,8)==0) continue;
        if(!best || cmp_version(t,best)>0) best=t;
    }
    return best;
}

/* ---- remote `use` URL: https://github.com/<org>/<repo-or-repo@ref>[/<Class>][#hash] */
typedef struct { char *org, *repo, *ref, *cls, *hash; } RemoteRef;

/* Two shapes after the host (matching the two established conventions):
     org/RepoAndClass        (repo name == class name)
     org/repo/Class          (repo name != class name)
   Returns 1 and fills *out on success; 0 if not a github.com reference we
   know how to handle (caller falls back to "reported, not fetched"). */
static int parse_remote_ref(const char *url, RemoteRef *out){
    memset(out,0,sizeof *out);
    const char *host="https://github.com/";
    if(strncmp(url,host,strlen(host))!=0) return 0;
    char *rest=xstrdup(url+strlen(host));
    char *hashsep=strchr(rest,'#');
    if(hashsep){ out->hash=xstrdup(hashsep+1); *hashsep=0; }
    Vec parts={0};
    for(char *tok=strtok(rest,"/"); tok; tok=strtok(NULL,"/")) vec_push(&parts,xstrdup(tok));
    if(parts.len!=2 && parts.len!=3) return 0;
    out->org=(char*)parts.data[0];
    char *repoAndRef=(char*)parts.data[1];
    char *at=strchr(repoAndRef,'@');
    if(at){ out->ref=xstrdup(at+1); *at=0; }
    out->repo=xstrdup(repoAndRef);
    out->cls = (parts.len==3) ? (char*)parts.data[2] : xstrdup(out->repo);
    return 1;
}
static char *build_remote_url(RemoteRef *rr, const char *ref, const char *hash){
    Buf b={0};
    buf_add(&b,"https://github.com/"); buf_add(&b,rr->org); buf_add(&b,"/"); buf_add(&b,rr->repo);
    if(ref){ buf_add(&b,"@"); buf_add(&b,ref); }
    if(strcmp(rr->repo,rr->cls)!=0){ buf_add(&b,"/"); buf_add(&b,rr->cls); }
    if(hash){ buf_add(&b,"#"); buf_add(&b,hash); }
    return b.p;
}
static char *sanitize_key(const char *s){
    char *r=xstrdup(s);
    for(char *p=r;*p;p++) if(*p=='/'||*p=='\\'||*p==':') *p='-';
    return r;
}

/* Replace the exact `use "url";` string on 1-based line `line` of `filepath`
   with `newurl` (in place). Used when the user accepts a pin/hash offer --
   the ONLY time cmm ever modifies a source file, and only after an explicit
   yes at the prompt. */
static void rewrite_use_url(const char *filepath, int line, const char *oldurl, const char *newurl){
    char *src=read_file(filepath); if(!src) return;
    Buf out={0}; int curline=1; const char *p=src;
    while(*p){
        const char *eol=strchr(p,'\n');
        size_t linelen = eol? (size_t)(eol-p) : strlen(p);
        if(curline==line){
            char *linebuf=xstrndup(p,linelen);
            char *found=strstr(linebuf,oldurl);
            if(found){
                size_t pre=(size_t)(found-linebuf);
                buf_addn(&out,linebuf,pre);
                buf_add(&out,newurl);
                buf_add(&out,found+strlen(oldurl));
            } else buf_addn(&out,p,linelen);
        } else buf_addn(&out,p,linelen);
        if(eol){ buf_add(&out,"\n"); p=eol+1; curline++; } else break;
    }
    write_file(filepath,out.p,out.len);
}

static char *prompt_line(void){
    char buf[256];
    if(!fgets(buf,sizeof buf,stdin)) return xstrdup("");
    size_t n=strlen(buf);
    while(n>0 && (buf[n-1]=='\n'||buf[n-1]=='\r')) buf[--n]=0;
    return xstrdup(buf);
}

/* If ref is exact (a commit, or a >=3-component version like v1.2.3) and has
   no "#hash" yet, offer to add one -- computed over the resolved class
   file's own bytes. Declining writes a marker next to the cached copy so
   the same build doesn't nag again on every rebuild. */
static void maybe_offer_hash(RemoteRef *rr, const char *usefile, int useline,
                              const char *curUrl, const char *ref, const char *destDir,
                              const char *classPath, int hashEligible){
    if(!hashEligible || rr->hash) return;
    char *declineMarker=path_join(destDir,".cmm-hash-declined");
    if(file_exists(declineMarker)) return;
    size_t zl; char *content=read_file_len(classPath,&zl);
    if(!content) return;
    char full[65]; net_sha256_hex((const unsigned char*)content,zl,full);
    printf("%s/%s@%s has no integrity hash. Add one? #%.12s [Y/n] ",rr->org,rr->repo,ref,full);
    fflush(stdout);
    char *ans=prompt_line();
    if(ans[0]=='n'||ans[0]=='N'){
        write_file(declineMarker,"",0);
        return;
    }
    if(ans[0]==0) return; /* non-interactive / empty stdin: skip silently */
    char *newurl=build_remote_url(rr,ref,xstrndup(full,12));
    rewrite_use_url(usefile,useline,curUrl,newurl);
    printf("  hash added: #%.12s\n",full);
}

/* Resolve a remote `use "https://github.com/...";`. Returns the local class
   file path, or NULL if this isn't a github.com reference (caller falls
   back to the existing "reported, not fetched" behavior). Dies on network/
   parse errors once it's committed to being a real fetch. */
static char *resolve_remote_use(const char *usefile, int useline, const char *url, int verbose){
    RemoteRef rr;
    if(!parse_remote_ref(url,&rr)) return NULL;

    char *fetcher=ensure_fetcher_bin(verbose);
    if(!fetcher) die("remote `use \"%s\";`: could not prepare the network fetch helper",url);

    int is_commit=0;
    if(rr.ref){
        size_t n=strlen(rr.ref);
        if(n>=7 && n<=40){
            is_commit=1;
            for(size_t k=0;k<n;k++) if(!isxdigit((unsigned char)rr.ref[k])){ is_commit=0; break; }
        }
    }

    char *fileDir=path_dirname(usefile);
    char *libsDir=path_join(fileDir,"libs");
    mkdir_p(libsDir);

    char *resolvedRef; char *cacheKey; const char *pinKind; int hashEligible;
    char *headSha=NULL; Vec tags={0};

    if(is_commit){
        resolvedRef=xstrdup(rr.ref); cacheKey=sanitize_key(xstrndup(rr.ref,12));
        pinKind="commit"; hashEligible=1;
    } else {
        /* need the tag/HEAD listing either way (floating, tag, or range) */
        char *tmp=path_join(cache_root(),"cmm-inforefs.tmp");
        mkdir_p(cache_root());
        char *infoUrl=sfmt("https://github.com/%s/%s.git/info/refs?service=git-upload-pack",rr.org,rr.repo);
        if(!fetcher_get(fetcher,infoUrl,tmp))
            die("remote `use \"%s\";`: could not reach %s (repo missing, private, or offline)",url,infoUrl);
        size_t blen; char *raw=read_file_len(tmp,&blen);
        remove(tmp);
        Vec refs={0}; parse_info_refs(raw,blen,&refs); refs_tag_names(&refs,&tags);
        if(refs.len==0) die("remote `use \"%s\";`: repo appears empty or unreadable",url);
        headSha=xstrdup(((RefEntry*)refs.data[0])->sha);

        if(!rr.ref){
            resolvedRef=NULL; cacheKey=sanitize_key(xstrndup(headSha,12));
            pinKind="floating"; hashEligible=0;
        } else {
            long v[8]; int nparts=parse_version(rr.ref,v,8);
            char *match=latest_matching(&tags,rr.ref);
            if(!match) for(int i=0;i<tags.len;i++)
                if(strcmp((char*)tags.data[i],rr.ref)==0){ match=(char*)tags.data[i]; break; }
            if(!match) die("remote `use \"%s\";`: no tag matching '%s' found in %s/%s",
                           url,rr.ref,rr.org,rr.repo);
            resolvedRef=xstrdup(match); cacheKey=sanitize_key(xstrdup(match));
            if(nparts>=3){ pinKind="tag"; hashEligible=1; } else { pinKind="range"; hashEligible=0; }
        }
    }

    char *destDir=path_join(libsDir,sfmt("%s@%s",rr.repo,cacheKey));
    char *classPath=fetcher_resolve(fetcher,destDir,rr.cls);
    int fresh=0;
    if(!classPath){
        fresh=1;
        char *zipUrl = is_commit
            ? sfmt("https://codeload.github.com/%s/%s/zip/%s",rr.org,rr.repo,rr.ref)
            : (!rr.ref
                ? sfmt("https://codeload.github.com/%s/%s/zip/%s",rr.org,rr.repo,headSha)
                : sfmt("https://codeload.github.com/%s/%s/zip/refs/tags/%s",rr.org,rr.repo,resolvedRef));
        classPath=fetcher_fetchzip(fetcher,zipUrl,destDir,rr.cls);
        if(!classPath) die("remote `use \"%s\";`: fetch failed (%s)",url,zipUrl);
        if(verbose) printf("  fetched %s/%s@%s -> %s\n",rr.org,rr.repo,cacheKey,destDir);
        else printf("  fetching %s/%s@%s\n",rr.org,rr.repo,cacheKey);
    }

    if(rr.hash){
        size_t zl; char *content=read_file_len(classPath,&zl);
        char full[65]; net_sha256_hex((const unsigned char*)content,zl,full);
        if(!hex_prefix_eq(full,rr.hash))
            die("remote `use \"%s\";`: integrity check failed for %s\n"
                "  expected #%s...\n  got      #%.*s...",
                url,classPath,rr.hash,(int)strlen(rr.hash),full);
    }

    if(!rr.ref){
        if(fresh){
            printf("%s/%s is not pinned (currently at %.12s).\n",rr.org,rr.repo,headSha);
            char *lt=tags.len>0?latest_tag(&tags):NULL;
            long lv[8]; int lvn=lt?parse_version(lt,lv,8):0;
            printf("Pin it?\n");
            if(lt && lvn>=1) printf("  [1] major  -> @v%ld\n",lv[0]);
            if(lt && lvn>=2) printf("  [2] minor  -> @v%ld.%ld\n",lv[0],lv[1]);
            if(lt)           printf("  [3] tag    -> @%s\n",lt);
            printf("  [4] commit -> @%.12s\n",headSha);
            printf("  [n] no (leave floating, default)\n> ");
            fflush(stdout);
            char *ans=prompt_line();
            char *chosenRef=NULL; int chosenExact=0;
            if(strcmp(ans,"1")==0 && lt && lvn>=1) chosenRef=sfmt("v%ld",lv[0]);
            else if(strcmp(ans,"2")==0 && lt && lvn>=2) chosenRef=sfmt("v%ld.%ld",lv[0],lv[1]);
            else if(strcmp(ans,"3")==0 && lt){ chosenRef=xstrdup(lt); chosenExact=1; }
            else if(strcmp(ans,"4")==0){ chosenRef=xstrndup(headSha,12); chosenExact=1; }
            if(chosenRef){
                char *newurl=build_remote_url(&rr,chosenRef,NULL);
                rewrite_use_url(usefile,useline,url,newurl);
                printf("  pinned: %s\n",newurl);
                if(chosenExact)
                    maybe_offer_hash(&rr,usefile,useline,newurl,chosenRef,destDir,classPath,1);
            }
        }
    } else {
        maybe_offer_hash(&rr,usefile,useline,url,rr.ref,destDir,classPath,hashEligible && !rr.hash);
    }

    return classPath;
}

/* files_out, if non-NULL, receives every resolved source file's absolute
   path (same list used internally to dedupe already-visited files) -- used
   by `cmm deps` and the `cmm reload` watcher to know what to watch. */
static char *load_program(const char *entry_path, Vec *remote, int verbose, Vec *files_out){
    char *entry_abs=abspath(entry_path);
    Vec pending={0}; Vec local_seen={0};
    Vec *seenv = files_out ? files_out : &local_seen;
    vec_push(&pending,entry_abs);
    while(pending.len){
        char *path=(char*)pending.data[--pending.len];
        int dup=0; for(int i=0;i<seenv->len;i++) if(strcmp((char*)seenv->data[i],path)==0){dup=1;break;}
        if(dup) continue; vec_push(seenv,path);
        if(!file_exists(path)) die("cannot find source file: %s",path);
        char *src=read_file(path); if(!src) die("cannot read %s",path);
        Module *m=parse_source(src,path);
        char *expected=base_noext(path);
        if(strcmp(m->classname,expected)!=0)
            die("%s: class '%s' must live in a file named '%s.cmm'",path,m->classname,m->classname);
        if(!find_class(m->classname)) vec_push(&g_program,m);
        /* Resolve this file's `use`s relative to ITS OWN directory, not the
           entry file's -- so a library can `use` its own local dependencies
           regardless of where the program that pulled it in lives. */
        char *file_dir=path_dirname(path);
        for(int i=0;i<m->nuses;i++){
            Use *u=m->uses[i];
            if(u->url){
                char *cand=resolve_remote_use(path,u->line,u->url,verbose);
                if(cand){ vec_push(&pending,cand); continue; }
                vec_push(remote,(void*)u->url); continue;
            }
            if(u->path){
                const char *name=path_basename(u->path);
                if(find_class(name)) continue;
                char *cand=resolve_use_path(u->path,file_dir);
                if(!cand)
                    die("%s: cannot resolve `use \"%s\";` — looked for %s.cmm "
                        "and %s/%s.cmm",path,u->path,u->path,u->path,name);
                vec_push(&pending,cand);
                continue;
            }
            const char *name=u->name;
            if(is_native_cls(name)) continue;
            if(find_class(name)) continue;
            char *cand=resolve_use(name, file_dir);
            if(!cand)
                die("%s: cannot resolve `use %s;` — no %s.cmm found next to this "
                    "file, in its libs/%s/, in $CMMC_PATH, or in the bundled "
                    "stdlib",path,name,name,name);
            vec_push(&pending,cand);
        }
    }
    return base_noext(entry_abs);
}

/* ---- backend C compiler ---- */
static int run_cmd(const char *cmd,int quiet){
    char *base = quiet ? sfmt("%s >%s 2>&1",cmd,NULLDEV) : xstrdup(cmd);
#ifdef _WIN32
    /* cmd.exe strips the outer quote pair when a command both starts and ends
       with '"'. Our compile commands do exactly that, which corrupts the
       executable name ("gcc" "...out.exe" -> gcc" ... "out.exe). Wrap the whole
       command in an extra quote pair so cmd strips ours, not the real ones. */
    char *full = sfmt("\"%s\"", base);
#else
    char *full = base;
#endif
    int rc=system(full);
    return rc;
}

/* Directory containing the running cmm executable (for bundled toolchains). */
static char *self_exe_dir(const char *argv0){
#ifdef _WIN32
    char buf[4096]; DWORD n=GetModuleFileNameA(NULL,buf,(DWORD)sizeof buf);
    if(n>0 && n<sizeof buf){ buf[n]=0; return path_dirname(buf); }
#else
    char buf[4096]; ssize_t n=readlink("/proc/self/exe",buf,sizeof buf-1);
    if(n>0){ buf[n]=0; return path_dirname(buf); }
#endif
    if(argv0 && strpbrk(argv0,"/\\")) return path_dirname(abspath(argv0));
    return xstrdup(".");   /* last resort: only bundle if cwd has one */
}
/* Full path to the running cmm executable itself (not just its directory) --
   used to re-invoke this same compiler as a subprocess, e.g. to build the
   network fetch helper (which is cmm source, not C -- it needs this
   compiler's own build pipeline, not a direct C-compiler invocation). */
static char *self_exe_path(const char *argv0){
#ifdef _WIN32
    char buf[4096]; DWORD n=GetModuleFileNameA(NULL,buf,(DWORD)sizeof buf);
    if(n>0 && n<sizeof buf){ buf[n]=0; return xstrdup(buf); }
#else
    char buf[4096]; ssize_t n=readlink("/proc/self/exe",buf,sizeof buf-1);
    if(n>0){ buf[n]=0; return xstrdup(buf); }
#endif
    if(argv0 && strpbrk(argv0,"/\\")) return abspath(argv0);
    return xstrdup(argv0?argv0:"cmm");
}

/* Resolved C toolchain (always zig cc, unless CMMC_CC/--cc overrides). */
static char *g_cc=NULL;          /* command / path to invoke               */
static const char *g_cc_override=NULL; /* from --cc or $CMMC_CC           */
static int   g_static=0;               /* --static: link statically       */
static int   g_no_verify=0;            /* --no-verify: drop CA bundle, no cert check */
static const char *g_target_os=NULL;   /* --target-os linux|windows|macos */

/* render the compiler command: a multi-word --cc (e.g. "zig cc -target ...")
   is emitted verbatim; a bare path is quoted. */
static void cc_prefix(char *buf, size_t n){
    if(g_cc && strchr(g_cc,' ')) snprintf(buf,n,"%s",g_cc);
    else snprintf(buf,n,"\"%s\"",g_cc?g_cc:"cc");
}
/* is the *target* Windows? defaults to the host unless --target-os overrides */
static int target_is_windows(void){
    if(g_target_os) return strcmp(g_target_os,"windows")==0;
#ifdef _WIN32
    return 1;
#else
    return 0;
#endif
}

static char *tool_in(const char *dir,const char *name);
/* Find a zig toolchain: $CMMC_ZIG, bundled bin/zig, zig on PATH, or the
   `python -m ziglang` pip package. Returns the command prefix or NULL. */
static char *find_zig(void){
    const char *e=getenv("CMMC_ZIG"); if(e&&*e) return xstrdup(e);
    if(g_self_dir){ char *p=tool_in(path_join(g_self_dir,"bin"),"zig"); if(p) return p; }
    if(run_cmd("zig version",1)==0) return xstrdup("zig");
    if(run_cmd("python3 -m ziglang version",1)==0) return xstrdup("python3 -m ziglang");
    if(run_cmd("python -m ziglang version",1)==0)  return xstrdup("python -m ziglang");
    return NULL;
}
static const char *g_target_name=NULL;   /* --target / --lambda */

/* Configure a cross-target preset (Amazon Linux). Uses zig as the backend. */
static void setup_target(void){
    if(!g_target_name) return;
    const char *zt; int stat=0; const char *tos="linux";
    if(!strcmp(g_target_name,"al2023")||!strcmp(g_target_name,"lambda")||
       !strcmp(g_target_name,"amazonlinux")) zt="x86_64-linux-gnu.2.34";
    else if(!strcmp(g_target_name,"al2023-arm64")) zt="aarch64-linux-gnu.2.34";
    else if(!strcmp(g_target_name,"al2023-static")){ zt="x86_64-linux-musl"; stat=1; }
    else if(!strcmp(g_target_name,"windows-x64")||!strcmp(g_target_name,"windows")||
            !strcmp(g_target_name,"win64")){ zt="x86_64-windows-gnu"; tos="windows"; }
    else if(!strcmp(g_target_name,"windows-arm64")){ zt="aarch64-windows-gnu"; tos="windows"; }
    else { die("unknown --target '%s' (use: al2023, al2023-arm64, al2023-static, windows-x64, windows-arm64)",g_target_name); return; }
    g_target_os=tos; if(stat) g_static=1;
    if(!g_cc && !g_cc_override && !getenv("CMMC_CC")){
        char *zig=find_zig();
        if(!zig) die("cross-compiling needs zig (one toolchain for all hosts).\n"
                     "  install once:  pip install ziglang     (Windows and Linux)\n"
                     "  or put zig from ziglang.org on PATH, or set CMMC_ZIG=<path>.");
        g_cc=sfmt("%s cc -target %s",zig,zt);
    }
}

static char *tool_in(const char *dir,const char *name){
    char *p=path_join(dir, sfmt("%s%s",name,EXESUF));
    if(file_exists(p)) return p;
    return NULL;
}

/* One toolchain: zig. An explicit CMMC_CC / --cc override (assumed gcc-like) is
   honored for power users; otherwise zig cc is required for every target. */
static void resolve_toolchain(void){
    if(g_cc) return;
    const char *ov = g_cc_override ? g_cc_override : getenv("CMMC_CC");
    if(ov && *ov){ g_cc=xstrdup(ov); return; }
    char *zig=find_zig();
    if(zig){ g_cc=sfmt("%s cc",zig); return; }
    /* g_cc stays NULL -> compile_to_exe() emits the install-zig error */
}


/* ---- temp dir + embedded runtime ---- */
static char *make_temp_dir(void){
#ifdef _WIN32
    char base[4096]; DWORD n=GetTempPathA(sizeof base,base); (void)n;
    char *dir=sfmt("%scmmc_%lu",base,(unsigned long)GetCurrentProcessId());
    _mkdir(dir); return dir;
#else
    char tmpl[]="/tmp/cmmcXXXXXX";
    char *d=mkdtemp(tmpl);
    if(!d) die("cannot create temp dir");
    return xstrdup(d);
#endif
}
static char *write_runtime(const char *tmpdir){
    char *h=path_join(tmpdir,"cmm_runtime.h");
    char *c=path_join(tmpdir,"cmm_runtime.c");
    write_file(h,(const char*)RUNTIME_H,(size_t)RUNTIME_H_len);
    write_file(c,(const char*)RUNTIME_C,(size_t)RUNTIME_C_len);
    return c;
}

/* ---- vendored mbedTLS: out-of-the-box, cross-platform TLS -------------- *
 * TLS is provided by a vendored mbedTLS tree (third_party/) that the active
 * C backend (zig) compiles for whatever target we're building — host, AL2023,
 * arm64, Windows. The combined object is built once per target and cached, so
 * only the first TLS build pays the ~15s; later builds just link it.         */
static char *g_tls_dir = NULL;        /* dir holding mbedtls/ + cmm_ca_certs.h */
static int   g_tls_dir_known = 0;
static char *g_tls_obj = NULL;        /* cached combined object for this target */

static int has_file(const char *dir,const char *rel){
    char *p=sfmt("%s/%s",dir,rel); int ok=file_exists(p); return ok;
}
static char *find_tls_dir(void){
    if(g_tls_dir_known) return g_tls_dir;
    g_tls_dir_known=1;
    const char *env=getenv("CMMC_TLS_DIR");
    if(env && *env && has_file(env,"mbedtls/include/mbedtls/ssl.h")){ g_tls_dir=xstrdup(env); return g_tls_dir; }
    if(g_self_dir){
        static const char *rels[]={"third_party","../third_party","../../third_party","../lib/third_party"};
        for(int i=0;i<4;i++){
            char *d=path_join(g_self_dir,(char*)rels[i]);
            if(has_file(d,"mbedtls/include/mbedtls/ssl.h") && has_file(d,"cmm_ca_certs.h")){ g_tls_dir=d; return d; }
        }
    }
    return NULL;
}
static char *cache_root(void){
    const char *c=getenv("CMMC_CACHE"); if(c&&*c) return xstrdup(c);
#ifdef _WIN32
    const char *la=getenv("LOCALAPPDATA"); if(la&&*la) return sfmt("%s\\cmm\\cache",la);
    return xstrdup("cmm-cache");
#else
    const char *h=getenv("HOME"); if(h&&*h) return sfmt("%s/.cache/cmm",h);
    return xstrdup("/tmp/cmm-cache");
#endif
}
static void mkdir_one(const char *p){
#ifdef _WIN32
    _mkdir(p);
#else
    mkdir(p,0755);
#endif
}
static void mkdir_p(const char *path){
    char *t=xstrdup(path); size_t n=strlen(t);
    for(size_t i=1;i<n;i++){ if(t[i]=='/'||t[i]=='\\'){ char c=t[i]; t[i]=0; mkdir_one(t); t[i]=c; } }
    mkdir_one(t); free(t);
}
/* Build (once) and cache the combined mbedTLS object for the current target.
   Returns the object path, or NULL if TLS can't be provided. */
static char *ensure_tls_lib(int verbose){
    if(g_tls_obj) return g_tls_obj;
    char *tdir=find_tls_dir();
    if(!tdir) return NULL;
    char *manifest=sfmt("%s/mbedtls/sources.list",tdir);
    char *list=read_file(manifest);
    if(!list){ return NULL; }
    /* Hash the config header + manifest into the cache filename so editing
       either (e.g. flipping on server TLS) invalidates old cached builds
       automatically, instead of silently linking a stale object. */
    unsigned long long h=1469598103934665603ULL;
    char *cfg=read_file(sfmt("%s/cmm_mbedtls_config.h",tdir));
    if(cfg){ for(char *p=cfg;*p;p++){ h^=(unsigned char)*p; h*=1099511628211ULL; } free(cfg); }
    for(char *p=list;*p;p++){ h^=(unsigned char)*p; h*=1099511628211ULL; }
    const char *key=g_target_name?g_target_name:(g_static?"host-static":"host");
    char *cdir=sfmt("%s%ctls%c%s",cache_root(),PATHSEP,PATHSEP,key);
    mkdir_p(cdir);
    char *objname=sfmt(target_is_windows()?"cmmtls_v2_%08lx.a":"cmmtls_v2_%08lx.o",(unsigned long)(h & 0xffffffffUL));
    char *obj=path_join(cdir, objname);
    if(file_exists(obj)){ g_tls_obj=obj; return obj; }
    char ccp[1024]; cc_prefix(ccp,sizeof ccp);
    if(verbose) fprintf(stderr,"  building TLS support for '%s' (one-time)...\n",key);

    if(target_is_windows()){
        /* COFF can't merge objects into one; build a cached static archive. */
        char *objdir=sfmt("%s%cobj",cdir,PATHSEP); mkdir_p(objdir);
        Buf objs={0};
        char *p=list;
        while(*p){
            char *nl=strchr(p,'\n'); if(nl)*nl=0;
            size_t L=strlen(p); if(L&&p[L-1]=='\r')p[L-1]=0;
            if(*p){
                char base[256]; snprintf(base,sizeof base,"%s",p);
                char *dot=strrchr(base,'.'); if(dot)*dot=0;
                char *o=sfmt("%s%c%s.o",objdir,PATHSEP,base);
                char *cc1=sfmt("%s -w -O2 -I\"%s/mbedtls/include\" -I\"%s\" \"-DMBEDTLS_CONFIG_FILE=<cmm_mbedtls_config.h>\" -c \"%s/mbedtls/library/%s\" -o \"%s\"",
                               ccp,tdir,tdir,tdir,p,o);
                if(run_cmd(cc1,verbose?0:1)!=0) return NULL;
                buf_addf(&objs," \"%s\"",o);
            }
            if(!nl) break; p=nl+1;
        }
        /* archiver mirrors the backend: '<zig> ar', else system ar */
        char *zig=find_zig();
        char *arp = zig ? sfmt("%s ar",zig) : (char*)"ar";
        char *arcmd=sfmt("%s rcs \"%s\"%s",arp,obj,objs.p);
        if(run_cmd(arcmd,verbose?0:1)!=0) return NULL;
        g_tls_obj=obj; return obj;
    }

    /* ELF/Mach: partial-link everything into one cached relocatable object. */
    Buf rsp={0};
    buf_addf(&rsp,"-w\n-O2\n-ffunction-sections\n-fdata-sections\n-I\"%s/mbedtls/include\"\n-I\"%s\"\n-DMBEDTLS_CONFIG_FILE=<cmm_mbedtls_config.h>\n-r\n",tdir,tdir);
    char *p=list;
    while(*p){
        char *nl=strchr(p,'\n'); if(nl)*nl=0;
        size_t L=strlen(p); if(L&&p[L-1]=='\r')p[L-1]=0;
        if(*p) buf_addf(&rsp,"\"%s/mbedtls/library/%s\"\n",tdir,p);
        if(!nl) break; p=nl+1;
    }
    buf_addf(&rsp,"-o\n\"%s\"\n",obj);
    char *rspf=path_join(cdir,"build.rsp");
    write_file(rspf,rsp.p,rsp.len);
    char *cmd=sfmt("%s @\"%s\"",ccp,rspf);
    if(run_cmd(cmd,verbose?0:1)!=0){ remove(obj); return NULL; }
    g_tls_obj=obj; return obj;
}

/* Build (once) and cache the compiled runtime object for this target + flags.
   The ~4000-line runtime otherwise recompiles on every build and dominates the
   time; caching it makes warm rebuilds several times faster. Keyed by target,
   flags, and a hash of the runtime source (+ TLS config), so a changed runtime
   or config invalidates the cache automatically. Returns the .o path or NULL. */
static char *ensure_runtime_obj(const char *runtime_c, const char *tmpdir,
                                int use_tls, int no_verify, int dbg, int verbose){
    unsigned long long h=1469598103934665603ULL;   /* FNV-1a over runtime src */
    char *src=read_file(runtime_c);
    if(src){ for(char *p=src;*p;p++){ h^=(unsigned char)*p; h*=1099511628211ULL; } free(src); }
    if(use_tls && g_tls_dir){                        /* config affects layout */
        char *cfg=read_file(sfmt("%s/cmm_mbedtls_config.h",g_tls_dir));
        if(cfg){ for(char *p=cfg;*p;p++){ h^=(unsigned char)*p; h*=1099511628211ULL; } free(cfg); }
    }
    const char *key=g_target_name?g_target_name:(g_static?"host-static":"host");
    char *cdir=sfmt("%s%crt%c%s",cache_root(),PATHSEP,PATHSEP,key);
    mkdir_p(cdir);
    char *obj=sfmt("%s%crt_%08lx_t%dv%dd%d.o",cdir,PATHSEP,
                   (unsigned long)(h & 0xffffffffUL),use_tls?1:0,no_verify?1:0,dbg?1:0);
    if(file_exists(obj)) return obj;
    Buf c={0}; char ccp[1024]; cc_prefix(ccp,sizeof ccp);
    buf_addf(&c,"%s -std=c99 %s -I\"%s\"",ccp, dbg?"-O0 -g -DCMM_DEBUG":"-O2 -ffunction-sections -fdata-sections", tmpdir);
    if(use_tls) buf_addf(&c," -DCMM_HAVE_TLS -I\"%s/mbedtls/include\" -I\"%s\" \"-DMBEDTLS_CONFIG_FILE=<cmm_mbedtls_config.h>\"",g_tls_dir,g_tls_dir);
    if(use_tls && no_verify) buf_add(&c," -DCMM_TLS_NO_VERIFY");
    buf_addf(&c," -c \"%s\" -o \"%s\"",runtime_c,obj);
    int rc=run_cmd(c.p,verbose?0:1); free(c.p);
    if(rc!=0){ remove(obj); return NULL; }           /* fall back to source compile */
    return file_exists(obj)?obj:NULL;
}

/* tls: 0=off, 1=auto, 2=on */
static void compile_to_exe(const char *c_path,const char *out_path,int verbose,int tls,int uses_http){
    setup_target();
    resolve_toolchain();
    if(!g_cc) die("zig toolchain not found.\n"
                  "  cmm compiles through zig (one C toolchain for every target). Options:\n"
                  "    - install zig:  pip install ziglang     (Windows, macOS, Linux)\n"
                  "    - or put zig from ziglang.org on PATH, or set CMMC_ZIG=<path>\n"
                  "    - advanced: set CMMC_CC=<gcc-like cc>, or pass --cc <path>");
    char *tmpdir=make_temp_dir();
    char *runtime_c=write_runtime(tmpdir);

    int use_tls=0;
    /* auto (tls==1): only link TLS if the program actually calls Http.* */
    int want_tls = (tls==2) || (tls==1 && uses_http);
    if(want_tls){
        if(ensure_tls_lib(verbose)) use_tls=1;
        else if(tls==2)
            die("TLS requested (--tls) but the bundled TLS library was not found.\n"
                "  cmm ships TLS as a vendored mbedTLS tree compiled by zig. Expected\n"
                "  a 'third_party/mbedtls' directory next to cmm (or set CMMC_TLS_DIR),\n"
                "  and a zig backend (pip install ziglang). See docs/networking.");
    }

    /* cached, precompiled runtime object (falls back to source if unavailable) */
    char *rt_obj=ensure_runtime_obj(runtime_c,tmpdir,use_tls,g_no_verify,g_debug,verbose);
    const char *rt_in = rt_obj ? rt_obj : runtime_c;

    Buf cmd={0};
    {                                      /* zig cc (gcc-like) */
        char ccp[1024]; cc_prefix(ccp,sizeof ccp);
        buf_addf(&cmd,"%s -std=c99 %s -I\"%s\"",ccp, g_debug?"-O0 -g -DCMM_DEBUG":"-O2 -ffunction-sections -fdata-sections", tmpdir);
        if(g_static) buf_add(&cmd," -static");
        if(use_tls) buf_addf(&cmd," -DCMM_HAVE_TLS -I\"%s/mbedtls/include\" -I\"%s\" \"-DMBEDTLS_CONFIG_FILE=<cmm_mbedtls_config.h>\"",g_tls_dir,g_tls_dir);
        if(use_tls && g_no_verify) buf_add(&cmd," -DCMM_TLS_NO_VERIFY");
        buf_addf(&cmd," \"%s\" \"%s\" -o \"%s\" -lm",c_path,rt_in,out_path);
        if(target_is_windows()) buf_add(&cmd," -lws2_32 -ladvapi32"); else buf_add(&cmd," -lpthread");
        if(use_tls && g_tls_obj){ buf_addf(&cmd," \"%s\"",g_tls_obj);
            if(target_is_windows()) buf_add(&cmd," -lbcrypt"); }
        if(!g_debug) buf_add(&cmd," -Wl,--gc-sections -s");
    }
    if(verbose||g_debug){
        printf("  cc: %s\n",g_cc);
        printf("  %s\n",cmd.p);
        printf("  TLS: %s\n", use_tls?"enabled (mbedTLS)":"disabled (https:// will return empty)");
    }
    int rc=run_cmd(cmd.p,0);
    remove(runtime_c);
    { char *h=path_join(tmpdir,"cmm_runtime.h"); remove(h); }
#ifndef _WIN32
    rmdir(tmpdir);
#endif
    if(rc!=0) die("C compiler failed");
}

/* ---- top-level build ---- */
static char *do_build(const char *entry_path,const char *out_opt,int emit_c,int keep_c,
                      int verbose,int tls,Vec *remote){
    char *entry=load_program(entry_path,remote,verbose,NULL);
    analyze_program();
    char *c_src=codegen_generate(entry);

    char *base=strip_ext(abspath(entry_path));
    char *c_path=sfmt("%s.c",base);
    write_file(c_path,c_src,strlen(c_src));

    const char *suf = g_target_os ? (strcmp(g_target_os,"windows")==0?".exe":"") : EXESUF;
    char *out_path = out_opt ? xstrdup(out_opt) : sfmt("%s%s",base,suf);
    if(emit_c){ if(verbose) printf("  wrote %s\n",c_path); return c_path; }
    int uses_http = strstr(c_src,"cmm_http_")!=NULL || strstr(c_src,"cmm_mysql_connect_tls")!=NULL
                    || strstr(c_src,"cmm_cert_")!=NULL || strstr(c_src,"cmm_serve_listen_tls")!=NULL;
    compile_to_exe(c_path,out_path,verbose,tls,uses_http);
    if(!keep_c) remove(c_path);
    return out_path;
}

/* ===================================================================== */
/* CLI                                                                   */
/* ===================================================================== */
static const char *USAGE =
    "cmm - the C-- (cmm) compiler\n"
    "Usage:\n"
    "    cmm build  <file.cmm> [-o OUT] [--emit-c] [--keep-c] [--tls|--no-tls] [-v]\n"
    "    cmm run    <file.cmm> [-v] [-- ARGS...]\n"
    "    cmm reload <file.cmm> [-v] [--debug] [--port N] [--concurrency N] [-- ARGS...]\n"
    "                                     # like run, but rebuilds and restarts\n"
    "                                     # whenever a file it depends on changes.\n"
    "                                     # if the file uses Lambda.next(), it is\n"
    "                                     # run behind a local dev bridge instead\n"
    "                                     # (--port: dev http port, default 8080;\n"
    "                                     #  --concurrency: handler instances, default 4).\n"
    "                                     # sets CMM_RELOAD=1 so a Server.cmm-based\n"
    "                                     # production server substitutes a loopback\n"
    "                                     # dev listener for its TLS/ACME startup\n"
    "    cmm emit   <file.cmm>            # write the generated C and stop\n"
    "    cmm check  <file.cmm>            # parse + type-check only; reports all errors\n"
    "    cmm deps   <file.cmm>            # list every file <file.cmm> resolves via use\n"
    "    --debug/-g on build/run/reload: -O0 -g, #line source maps, CMM_DEBUG runtime\n"
    "    cmm version\n";

static void print_remote(Vec *remote){
    if(remote->len==0) return;
    fprintf(stderr,"note: remote `use \"<url>\";` imports are not fetched in this build; "
                   "referenced classes must be available locally:\n");
    for(int i=0;i<remote->len;i++) fprintf(stderr,"      %s\n",(char*)remote->data[i]);
}

static int cmd_build(int argc,char **argv,int do_emit){
    const char *out=NULL,*file=NULL; int emit_c=do_emit,keep_c=0,verbose=0,tls=1;
    for(int i=0;i<argc;i++){
        char *a=argv[i];
        if((strcmp(a,"-o")==0||strcmp(a,"--out")==0)&&i+1<argc) out=argv[++i];
        else if(strcmp(a,"--emit-c")==0) emit_c=1;
        else if(strcmp(a,"--keep-c")==0) keep_c=1;
        else if(strcmp(a,"--no-tls")==0) tls=0;
        else if(strcmp(a,"--tls")==0) tls=2;
        else if(strcmp(a,"--no-verify")==0) g_no_verify=1;
        else if(strcmp(a,"--cc")==0 && i+1<argc) g_cc_override=argv[++i];
        else if(strcmp(a,"--static")==0) g_static=1;
        else if(strcmp(a,"--target")==0 && i+1<argc) g_target_name=argv[++i];
        else if(strcmp(a,"--target-os")==0 && i+1<argc) g_target_os=argv[++i];
        else if(strcmp(a,"--lambda")==0) g_target_name="al2023";
        else if(strcmp(a,"-v")==0||strcmp(a,"--verbose")==0) verbose=1;
        else if(strcmp(a,"--debug")==0||strcmp(a,"-g")==0){ g_debug=1; keep_c=1; }
        else file=a;
    }
    if(!file){ fprintf(stderr,"cmm build: expected exactly one .cmm file\n"); return 2; }
    Vec remote={0};
    char *res=do_build(file,out,emit_c,keep_c,verbose,tls,&remote);
    if(emit_c){ printf("%s\n",res); return 0; }
    printf("built %s\n",res);
    print_remote(&remote);
    return 0;
}

static int cmd_run(int argc,char **argv){
    int verbose=0; const char *file=NULL; int passthru_at=-1;
    for(int i=0;i<argc;i++){
        if(strcmp(argv[i],"--")==0){ passthru_at=i; break; }
        if(strcmp(argv[i],"-v")==0||strcmp(argv[i],"--verbose")==0) verbose=1;
        else if(strcmp(argv[i],"--cc")==0 && i+1<argc) g_cc_override=argv[++i];
        else if(strcmp(argv[i],"--static")==0) g_static=1;
        else if(strcmp(argv[i],"--target")==0 && i+1<argc) g_target_name=argv[++i];
        else if(strcmp(argv[i],"--target-os")==0 && i+1<argc) g_target_os=argv[++i];
        else if(strcmp(argv[i],"--lambda")==0) g_target_name="al2023";
        else if(strcmp(argv[i],"--no-tls")==0) { /* run always tries tls; ignore */ }
        else if(strcmp(argv[i],"--debug")==0||strcmp(argv[i],"-g")==0) g_debug=1;
        else file=argv[i];
    }
    if(!file){ fprintf(stderr,"cmm run: expected exactly one .cmm file\n"); return 2; }
    Vec remote={0};
    char *exe=do_build(file,NULL,0,0,verbose,1,&remote);
    print_remote(&remote);
    Buf cmd={0}; buf_addf(&cmd,"\"%s\"",exe);
    if(passthru_at>=0) for(int i=passthru_at+1;i<argc;i++) buf_addf(&cmd," \"%s\"",argv[i]);
    int rc=system(cmd.p);
#ifdef _WIN32
    return rc;
#else
    if(rc==-1) return 1;
    return (rc&0x7f)? 128+(rc&0x7f) : ((rc>>8)&0xff);
#endif
}

static int cmd_check(int argc,char **argv){
    const char *file=NULL;
    for(int i=0;i<argc;i++){ if(argv[i][0]!='-') file=argv[i]; }
    if(!file){ fprintf(stderr,"cmm check: expected exactly one .cmm file\n"); return 2; }
    Vec remote={0};
    g_collect=1;
    load_program(file,&remote,0,NULL);
    analyze_program();
    for(int i=0;i<g_nadiags;i++)
        fprintf(stderr,"%s:%d:%d: error: %s\n",
            g_adiags[i].file?g_adiags[i].file:"<input>",
            g_adiags[i].line, g_adiags[i].col, g_adiags[i].msg);
    return g_nadiags?1:0;
}

/* Print every source file <file> pulls in (itself + every resolved `use`,
   transitively), one absolute path per line -- parsing only, no analysis or
   codegen. Used by `cmm reload` to build its watch list, but also generally
   useful on its own (e.g. for a build system or editor to know what a
   program depends on). */
static int cmd_deps(int argc,char **argv){
    const char *file=NULL;
    for(int i=0;i<argc;i++){ if(argv[i][0]!='-') file=argv[i]; }
    if(!file){ fprintf(stderr,"cmm deps: expected exactly one .cmm file\n"); return 2; }
    Vec remote={0}, files={0};
    load_program(file,&remote,0,&files);
    for(int i=0;i<files.len;i++) printf("%s\n",(char*)files.data[i]);
    return 0;
}

/* ===================================================================== */
/* `cmm reload`: run + watch-and-restart on file changes                 */
/* ===================================================================== */
/* Plain mtime polling, not an OS file-change-notification API (inotify /
   ReadDirectoryChangesW / FSEvents) -- one loop that behaves the same way
   on every platform, at the cost of a small, human-imperceptible latency
   instead of an instant OS-pushed event. */
#define RELOAD_POLL_MS      300
#define RELOAD_DEBOUNCE_MS  200
#define BRIDGE_STARTUP_MS   250

static volatile sig_atomic_t g_reload_stop = 0;
static void reload_sigint(int sig){ (void)sig; g_reload_stop = 1; }

static void sleep_ms(int ms){
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts; ts.tv_sec=ms/1000; ts.tv_nsec=(long)(ms%1000)*1000000L;
    nanosleep(&ts,NULL);
#endif
}
/* Last-modified time as a comparable number; -1 if the file doesn't exist
   (a deleted dependency counts as "changed", so it triggers a rebuild that
   will then report the real "cannot find source file" error). */
static long long file_mtime(const char *path){
    struct stat st;
    if(stat(path,&st)!=0) return -1;
    return (long long)st.st_mtime;
}

#ifdef _WIN32
typedef struct { PROCESS_INFORMATION pi; int active; } ChildProc;
static int child_spawn(ChildProc *cp, const char *cmdline){
    STARTUPINFOA si; ZeroMemory(&si,sizeof si); si.cb=sizeof si;
    ZeroMemory(&cp->pi,sizeof cp->pi);
    char *mut=xstrdup(cmdline); /* CreateProcessA may write into this buffer */
    BOOL ok=CreateProcessA(NULL,mut,NULL,NULL,TRUE,0,NULL,NULL,&si,&cp->pi);
    cp->active = ok?1:0;
    return ok?0:-1;
}
/* 0 = still running, 1 = exited (exitcode set if non-NULL). timeout_ms=0
   means "check once, don't block". */
static int child_poll(ChildProc *cp, int timeout_ms, int *exitcode){
    if(!cp->active) return 1;
    DWORD r=WaitForSingleObject(cp->pi.hProcess,(DWORD)timeout_ms);
    if(r==WAIT_TIMEOUT) return 0;
    DWORD code=0; GetExitCodeProcess(cp->pi.hProcess,&code);
    if(exitcode) *exitcode=(int)code;
    CloseHandle(cp->pi.hProcess); CloseHandle(cp->pi.hThread);
    cp->active=0;
    return 1;
}
static void child_kill(ChildProc *cp){
    if(!cp->active) return;
    TerminateProcess(cp->pi.hProcess,130);
    WaitForSingleObject(cp->pi.hProcess,2000);
    CloseHandle(cp->pi.hProcess); CloseHandle(cp->pi.hThread);
    cp->active=0;
}
static long cmm_getpid(void){ return (long)GetCurrentProcessId(); }
#else
typedef struct { pid_t pid; int active; } ChildProc;
static int child_spawn(ChildProc *cp, const char *cmdline){
    pid_t pid=fork();
    if(pid<0) return -1;
    if(pid==0){ execl("/bin/sh","sh","-c",cmdline,(char*)NULL); _exit(127); }
    cp->pid=pid; cp->active=1;
    return 0;
}
static int child_poll(ChildProc *cp, int timeout_ms, int *exitcode){
    if(!cp->active) return 1;
    int waited=0, step=timeout_ms<50?(timeout_ms>0?timeout_ms:1):50;
    while(1){
        int status;
        pid_t r=waitpid(cp->pid,&status,WNOHANG);
        if(r==cp->pid){
            if(exitcode) *exitcode = WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);
            cp->active=0; return 1;
        }
        if(waited>=timeout_ms) return 0;
        sleep_ms(step); waited+=step;
    }
}
static void child_kill(ChildProc *cp){
    if(!cp->active) return;
    kill(cp->pid,SIGTERM);
    int status,waited=0;
    while(waited<2000){
        if(waitpid(cp->pid,&status,WNOHANG)==cp->pid){ cp->active=0; return; }
        sleep_ms(50); waited+=50;
    }
    kill(cp->pid,SIGKILL);
    waitpid(cp->pid,&status,0);
    cp->active=0;
}
static long cmm_getpid(void){ return (long)getpid(); }
#endif

/* Runs "<self> deps <file>" and parses its stdout (one path per line) into
   *files. Returns 1 on success (>=1 file), 0 on failure -- a parse/resolve
   error, which the child already printed to stderr. */
static int reload_get_deps(const char *file, Vec *files){
    char *cmd=sfmt("\"%s\" deps \"%s\"",g_self_exe,file);
    char *out=capture_cmd(cmd);
    if(!out || !*out) return 0;
    char *dup=xstrdup(out);
    for(char *tok=strtok(dup,"\n"); tok; tok=strtok(NULL,"\n")){
        size_t n=strlen(tok); while(n>0 && tok[n-1]=='\r') tok[--n]=0;
        if(n>0) vec_push(files,xstrndup(tok,n));
    }
    return files->len>0;
}

/* `reload` sets one env var per handler instance before spawning it, so the
   child inherits it via its process-creation-time environment snapshot
   (CreateProcess with a NULL environment block inherits the caller's current
   block on Windows; fork() inherits the caller's current environment on
   POSIX) -- no per-child environment block needs to be built by hand. */
#ifdef _WIN32
static void set_env(const char *name,const char *val){ _putenv_s(name,val); }
#else
static void set_env(const char *name,const char *val){ setenv(name,val,1); }
#endif

/* True if the ENTRY file itself (not its dependencies) directly calls
   Lambda.next() -- the signal `cmm reload` uses to switch into local-dev-
   server-via-bridge mode instead of running the handler standalone (which
   would just hang on its first Lambda.next(), since there is no real
   Runtime API to talk to).
   Deliberately scoped to the entry file alone, not the full deps list: a
   file can pull in Server.cmm (which itself calls Lambda.next() internally,
   to support real Lambda deployment) without itself being Lambda-shaped --
   e.g. a plain production-server file. Scanning every dependency's text
   would misdetect any such file as needing the bridge it doesn't want. */
static int deps_has_lambda(const char *entryFile){
    char *src=read_file(entryFile);
    return src && strstr(src,"Lambda.next(")!=NULL;
}

/* ---- Lambda local-dev bridge ----
   Bridges real local HTTP traffic to N unmodified Lambda handler subprocess
   instances via their own Lambda.next()/Lambda.success() calls, giving each
   instance a dedicated loopback "Runtime API" of its own. Serve.listen/next/
   respond already builds/consumes the exact same Lambda Function URL event
   shape the real Runtime API uses, so the real-HTTP side is just Serve; only
   the Runtime API side (the two fixed-path endpoints Lambda.next/success
   expect) needs hand-rolled parsing, via the generic Socket.listen/accept.
   Built once (like CmmFetch), cached under cache_root()/lambdabridge/. */
static const char *CMM_LAMBDA_BRIDGE_SRC =
"class CmmLambdaBridge;\n"
"\n"
"// Bridges real local HTTP traffic to an unmodified Lambda handler subprocess's\n"
"// own Lambda.next()/Lambda.success() calls -- N concurrent lanes, each with\n"
"// its own dedicated handler subprocess instance and its own tiny Runtime API\n"
"// listener, matching how AWS itself achieves concurrency (multiple execution\n"
"// environments, each single-threaded). Serve.listen/next/respond already\n"
"// builds/consumes the exact same Lambda Function URL event shape the real\n"
"// Runtime API uses, so the \"real HTTP\" side is just Serve; only the Runtime\n"
"// API side (the two fixed-path endpoints Lambda.next/success expect) needs\n"
"// hand-rolled parsing here, via the generic Socket.listen/accept added for\n"
"// this.\n"
"\n"
"fn readUntilHeadersEnd(conn: Socket) -> String {\n"
"    acc = \"\";\n"
"    tries = 0;\n"
"    found = false;\n"
"    while ((not found) and (tries < 200)) {\n"
"        chunk = conn.read(4096);\n"
"        clen = chunk.length();\n"
"        if (clen > 0) {\n"
"            acc = acc + chunk;\n"
"        }\n"
"        found = acc.contains(\"\\r\\n\\r\\n\");\n"
"        tries = tries + 1;\n"
"    }\n"
"    return acc;\n"
"}\n"
"\n"
"fn contentLength(headText: String) -> Int {\n"
"    idx = headText.indexOf(\"Content-Length:\");\n"
"    if (idx < 0) {\n"
"        return 0 - 1;\n"
"    }\n"
"    rest = headText.substring(idx + 15, headText.length());\n"
"    rest = rest.trim();\n"
"    nl = rest.indexOf(\"\\r\\n\");\n"
"    hasNl = (nl >= 0);\n"
"    if (hasNl) {\n"
"        rest = rest.substring(0, nl);\n"
"    }\n"
"    rest = rest.trim();\n"
"    n = rest.toInt();\n"
"    return n;\n"
"}\n"
"\n"
"fn respondNext(conn: Socket, reqId: String, eventBody: String) {\n"
"    n = eventBody.length();\n"
"    resp = \"HTTP/1.1 200 OK\\r\\n\";\n"
"    resp = resp + (\"Lambda-Runtime-Aws-Request-Id: \" + (reqId + \"\\r\\n\"));\n"
"    resp = resp + \"Content-Type: application/json\\r\\n\";\n"
"    resp = resp + (\"Content-Length: \" + (n.toStr() + \"\\r\\n\"));\n"
"    resp = resp + \"Connection: close\\r\\n\\r\\n\";\n"
"    resp = resp + eventBody;\n"
"    conn.write(resp);\n"
"    conn.close();\n"
"}\n"
"\n"
"fn acceptResponse(rtListen: Socket) -> String {\n"
"    conn = rtListen.accept();\n"
"    raw = readUntilHeadersEnd(conn);\n"
"    hend = raw.indexOf(\"\\r\\n\\r\\n\");\n"
"    head = raw;\n"
"    body = \"\";\n"
"    hasEnd = (hend >= 0);\n"
"    if (hasEnd) {\n"
"        head = raw.substring(0, hend);\n"
"        body = raw.substring(hend + 4, raw.length());\n"
"    }\n"
"    want = contentLength(head);\n"
"    if (want < 0) {\n"
"        want = 0;\n"
"    }\n"
"    have = body.length();\n"
"    keepGoing = (have < want);\n"
"    while (keepGoing) {\n"
"        need = want - have;\n"
"        chunk = conn.read(need);\n"
"        cl = chunk.length();\n"
"        isZero = (cl == 0);\n"
"        if (isZero) {\n"
"            have = want;\n"
"        } else {\n"
"            body = body + chunk;\n"
"            have = have + cl;\n"
"        }\n"
"        keepGoing = (have < want);\n"
"    }\n"
"    ack = \"HTTP/1.1 202 Accepted\\r\\nContent-Length: 0\\r\\nConnection: close\\r\\n\\r\\n\";\n"
"    conn.write(ack);\n"
"    conn.close();\n"
"    return body;\n"
"}\n"
"\n"
"fn lane(rtPort: Int, laneId: Int) {\n"
"    rtListen = Socket.listen(rtPort);\n"
"    if (not rtListen) {\n"
"        Console.println(\"bridge: could not bind a runtime-api port\");\n"
"        return;\n"
"    }\n"
"    n = 0;\n"
"    while (true) {\n"
"        nextConn = rtListen.accept();\n"
"        rawNext = readUntilHeadersEnd(nextConn);\n"
"        ev = Serve.next();\n"
"        n = n + 1;\n"
"        reqId = (\"local-\" + (laneId.toStr() + (\"-\" + n.toStr())));\n"
"        respondNext(nextConn, reqId, ev);\n"
"        body = acceptResponse(rtListen);\n"
"        Serve.respond(body);\n"
"    }\n"
"}\n"
"\n"
"fn main() {\n"
"    args = Sys.args();\n"
"    devPort = args.get(1).toInt();\n"
"    basePort = args.get(2).toInt();\n"
"    concurrency = args.get(3).toInt();\n"
"    ok = Serve.listen(devPort);\n"
"    if (not ok) {\n"
"        Console.println(\"bridge: dev listen failed\");\n"
"        Sys.exit(1);\n"
"    }\n"
"    Console.print(\"bridge: dev http on \");\n"
"    Console.print(devPort);\n"
"    Console.print(\", runtime api ports \");\n"
"    Console.print(basePort);\n"
"    Console.print(\"..\");\n"
"    lastPort = (basePort + concurrency) - 1;\n"
"    Console.println(lastPort);\n"
"\n"
"    jobs: List[Job[Void]];\n"
"    i = 0;\n"
"    while (i < concurrency) {\n"
"        p = basePort + i;\n"
"        j = run lane(p, i);\n"
"        jobs.add(j);\n"
"        i = i + 1;\n"
"    }\n"
"    i = 0;\n"
"    while (i < concurrency) {\n"
"        job = jobs.get(i);\n"
"        wait job;\n"
"        i = i + 1;\n"
"    }\n"
"}\n";

/* Build (once, cached under cache_root()/lambdabridge/<version>/) the bridge
   helper, the same way ensure_fetcher_bin builds CmmFetch. */
static char *ensure_bridge_bin(int verbose){
    char *dir=sfmt("%s%clambdabridge%c%s",cache_root(),PATHSEP,PATHSEP,CMMC_VERSION);
    mkdir_p(dir);
    char *bin=path_join(dir,sfmt("CmmLambdaBridge%s",EXESUF));
    if(file_exists(bin)) return bin;
    char *src=path_join(dir,"CmmLambdaBridge.cmm");
    write_file(src,CMM_LAMBDA_BRIDGE_SRC,strlen(CMM_LAMBDA_BRIDGE_SRC));
    const char *self = g_self_exe ? g_self_exe : "cmm";
    char *cmd=sfmt("\"%s\" build \"%s\" -o \"%s\"",self,src,bin);
    if(verbose) printf("  building lambda dev-bridge helper (one-time): %s\n",cmd);
    int rc=run_cmd(cmd,!verbose);
    if(rc!=0 || !file_exists(bin)){
        fprintf(stderr,"error: could not build the lambda dev-bridge helper\n");
        return NULL;
    }
    return bin;
}

/* A watch list's mtimes, snapshotted once so later polls can diff against
   it cheaply. */
typedef struct { Vec *files; Vec mtimes; } WatchState;
static void watch_snapshot(WatchState *w, Vec *files){
    w->files=files; w->mtimes.data=NULL; w->mtimes.len=0; w->mtimes.cap=0;
    for(int i=0;i<files->len;i++){
        long long *t=(long long*)xmalloc(sizeof(long long));
        *t=file_mtime((char*)files->data[i]);
        vec_push(&w->mtimes,t);
    }
}
static int watch_changed(WatchState *w){
    for(int i=0;i<w->files->len;i++){
        long long now=file_mtime((char*)w->files->data[i]);
        long long was=*(long long*)w->mtimes.data[i];
        if(now!=was) return 1;
    }
    return 0;
}

static int cmd_reload(int argc,char **argv){
    int verbose=0; const char *file=NULL; int passthru_at=-1; int dbg=0;
    int devPort=8080, concurrency=4;
    for(int i=0;i<argc;i++){
        if(strcmp(argv[i],"--")==0){ passthru_at=i; break; }
        if(strcmp(argv[i],"-v")==0||strcmp(argv[i],"--verbose")==0) verbose=1;
        else if(strcmp(argv[i],"--debug")==0||strcmp(argv[i],"-g")==0) dbg=1;
        else if(strcmp(argv[i],"--port")==0 && i+1<argc) devPort=atoi(argv[++i]);
        else if(strcmp(argv[i],"--concurrency")==0 && i+1<argc) concurrency=atoi(argv[++i]);
        else if(argv[i][0]=='-'){
            fprintf(stderr,"cmm reload: unknown flag '%s'\n",argv[i]);
            return 2;
        } else if(file){
            fprintf(stderr,"cmm reload: expected exactly one .cmm file\n");
            return 2;
        } else file=argv[i];
    }
    if(!file){ fprintf(stderr,"cmm reload: expected exactly one .cmm file\n"); return 2; }
    if(concurrency<1) concurrency=1;
    char *fileAbs=abspath(file);

    signal(SIGINT, reload_sigint);
#ifdef SIGTERM
    signal(SIGTERM, reload_sigint);
#endif

    char *rdir=sfmt("%s%creload%c%ld",cache_root(),PATHSEP,PATHSEP,cmm_getpid());
    mkdir_p(rdir);
    char *baseNoExt=strip_ext(path_basename(fileAbs));
    int cycle=0;
    char *prevBin=NULL;

    Buf passthru={0};
    if(passthru_at>=0) for(int i=passthru_at+1;i<argc;i++) buf_addf(&passthru," \"%s\"",argv[i]);

    printf("== cmm reload: watching %s ==\n",fileAbs);
    fflush(stdout);

    /* Lambda auto-detection happens once, the first time deps resolve
       cleanly -- if the handler uses Lambda.next(), running it standalone
       would just hang on its first call (no real Runtime API to talk to),
       so it's run behind the bridge instead, with zero code changes. */
    int lambdaChecked=0, lambdaMode=0;
    char *bridgeBin=NULL;
    int basePort=devPort+1000;

    /* procs[0] is the bridge and procs[1..concurrency] are handler instances
       in lambda mode; procs[0] alone is the plain run in normal mode. Sized
       for the largest case up front; nprocs tracks how many are live. */
    int maxProcs=concurrency+1;
    ChildProc *procs=(ChildProc*)xmalloc(sizeof(ChildProc)*(size_t)maxProcs);
    for(int i=0;i<maxProcs;i++) procs[i].active=0;
    int nprocs=0;

    while(!g_reload_stop){
        cycle++;
        Vec files={0};
        int depsOk=reload_get_deps(fileAbs,&files);
        if(!depsOk){
            printf("  (fix the error above -- waiting for changes to %s)\n",fileAbs);
            Vec fallback={0}; vec_push(&fallback,fileAbs);
            WatchState w; watch_snapshot(&w,&fallback);
            while(!g_reload_stop && !watch_changed(&w)) sleep_ms(RELOAD_POLL_MS);
            if(g_reload_stop) break;
            sleep_ms(RELOAD_DEBOUNCE_MS);
            continue;
        }

        if(!lambdaChecked){
            lambdaChecked=1;
            if(deps_has_lambda(fileAbs)){
                bridgeBin=ensure_bridge_bin(verbose);
                if(!bridgeBin)
                    fprintf(stderr,"cmm reload: falling back to plain mode (bridge build failed)\n");
                else{
                    lambdaMode=1;
                    printf("  Lambda handler detected -- local dev server: http://127.0.0.1:%d (concurrency %d)\n",devPort,concurrency);
                }
                fflush(stdout);
            }
        }

        char *bin=sfmt("%s%c%s_%d%s",rdir,PATHSEP,baseNoExt,cycle,EXESUF);
        Buf bcmd={0}; buf_addf(&bcmd,"\"%s\" build \"%s\" -o \"%s\"",g_self_exe,fileAbs,bin);
        if(verbose) buf_add(&bcmd," -v");
        if(dbg) buf_add(&bcmd," --debug");
        int brc=run_cmd(bcmd.p,0);

        WatchState w; watch_snapshot(&w,&files);

        if(brc!=0 || !file_exists(bin)){
            printf("  (build failed -- waiting for changes...)\n");
            fflush(stdout);
        } else {
            if(prevBin) remove(prevBin);
            prevBin=bin;
            printf("  running (cycle %d)...\n",cycle);
            fflush(stdout);
            nprocs=0;
            if(lambdaMode){
                /* bridge first, so its runtime-api ports are bound before
                   any handler instance tries to talk to them */
                char *brcmd=sfmt("\"%s\" %d %d %d",bridgeBin,devPort,basePort,concurrency);
                if(child_spawn(&procs[nprocs],brcmd)!=0)
                    fprintf(stderr,"error: could not start lambda dev-bridge\n");
                nprocs++;
                sleep_ms(BRIDGE_STARTUP_MS);
                for(int i=0;i<concurrency;i++){
                    char *rtapi=sfmt("127.0.0.1:%d",basePort+i);
                    set_env("AWS_LAMBDA_RUNTIME_API",rtapi);
                    Buf rcmd={0}; buf_addf(&rcmd,"\"%s\"",bin);
                    if(passthru.len) buf_addn(&rcmd,passthru.p,passthru.len);
                    if(child_spawn(&procs[nprocs],rcmd.p)!=0)
                        fprintf(stderr,"error: could not start handler instance %d\n",i);
                    nprocs++;
                }
            } else {
                /* Tells a production-server-shaped file (see Server.cmm's
                   isReloadDev()) to substitute a loopback dev listener for
                   its real TLS/ACME startup -- the same "auto dev mode"
                   idea as the Lambda bridge above, just needing nothing
                   more than one env var since a plain reload run is already
                   a single ordinary process. */
                set_env("CMM_RELOAD","1");
                Buf rcmd={0}; buf_addf(&rcmd,"\"%s\"",bin);
                if(passthru.len) buf_addn(&rcmd,passthru.p,passthru.len);
                if(child_spawn(&procs[nprocs],rcmd.p)!=0)
                    fprintf(stderr,"error: could not start %s\n",bin);
                nprocs++;
            }
        }

        int changed=0;
        while(!g_reload_stop){
            for(int i=0;i<nprocs;i++){
                int exitcode;
                if(procs[i].active && child_poll(&procs[i],0,&exitcode)){
                    printf("  process %d exited (code %d)\n",i,exitcode);
                    fflush(stdout);
                }
            }
            if(watch_changed(&w)){ changed=1; break; }
            sleep_ms(RELOAD_POLL_MS);
        }
        if(g_reload_stop) break;
        if(changed){
            sleep_ms(RELOAD_DEBOUNCE_MS); /* let a multi-step save settle */
            printf("  change detected, rebuilding...\n");
            fflush(stdout);
            for(int i=0;i<nprocs;i++) child_kill(&procs[i]);
        }
    }
    for(int i=0;i<nprocs;i++) child_kill(&procs[i]);
    if(prevBin) remove(prevBin);
    printf("\n== cmm reload: stopped ==\n");
    fflush(stdout);
    return 0;
}

int main(int argc,char **argv){
    init_tables();
    g_self_dir = self_exe_dir(argc>0?argv[0]:NULL);
    g_self_exe = self_exe_path(argc>0?argv[0]:NULL);
    if(argc<2){ fputs(USAGE,stderr); return 2; }
    const char *cmd=argv[1];
    if(strcmp(cmd,"build")==0)  return cmd_build(argc-2,argv+2,0);
    if(strcmp(cmd,"run")==0)    return cmd_run(argc-2,argv+2);
    if(strcmp(cmd,"reload")==0) return cmd_reload(argc-2,argv+2);
    if(strcmp(cmd,"emit")==0)   return cmd_build(argc-2,argv+2,1);
    if(strcmp(cmd,"check")==0)  return cmd_check(argc-2,argv+2);
    if(strcmp(cmd,"deps")==0)   return cmd_deps(argc-2,argv+2);
    if(strcmp(cmd,"version")==0||strcmp(cmd,"--version")==0||strcmp(cmd,"-V")==0){ printf("cmm %s\n",CMMC_VERSION); return 0; }
    if(strcmp(cmd,"help")==0||strcmp(cmd,"--help")==0||strcmp(cmd,"-h")==0){ fputs(USAGE,stdout); return 0; }
    fprintf(stderr,"cmm: unknown command '%s'\n",cmd); fputs(USAGE,stderr); return 2;
}
