/* funk.h -- compiler data structures shared by all passes.
   Pipeline: lex+layout -> parse (desugar) -> check (SCC, inference)
             -> resolve (closure conversion) -> interp | cgen */
#ifndef FUNK_H
#define FUNK_H

#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

/* ------------------------------------------------------------------ util */

void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t size);
void *xrealloc(void *p, size_t n);
void xfree(void *p);            /* of xmalloc, xcalloc, xrealloc and xsprintf only */
void compiler_free_all(void);   /* every block above of this session: at its end */
void compile_budget(bool on);   /* limit the allocations of one compile_chunk */
char *xsprintf(const char *fmt, ...);
const char *intern(const char *s);
/* a name as a message shows it: $m.Class.Type.method as method@Type */
const char *shown_name(const char *s);
const char *intern_n(const char *s, size_t n);
const char *base_name(const char *name); /* a clone's or copy's name without its suffixes: map@Int, f@own0, f/$f1 */
void opt_note(int line, const char *fmt, ...); /* for funk_opt_report, if it is on */
char *read_file(const char *path, size_t *len);
#define NEW(T) ((T *)xcalloc(1, sizeof(T)))
/* memcpy and memmove of n bytes, which may be 0 from an empty array that
   is NULL: C makes a NULL argument undefined even then, and glibc's
   declarations let UBSan report it. */
static inline void *copy_n(void *d, const void *s, size_t n) { return n ? memcpy(d, s, n) : d; }
static inline void *move_n(void *d, const void *s, size_t n) { return n ? memmove(d, s, n) : d; }

#define VEC(T) struct { T *a; int n, cap; }
typedef VEC(char *) Argv;
typedef VEC(const char *) Strs;
Argv cc_argv(void);      /* the words of $CC, or `cc` */
int spawn_wait(Argv *a); /* runs a, which it NULL-terminates; the exit status, or -1 */
int spawn_wait_err(Argv *a, const char *err); /* spawn_wait, with its stderr in the file err if not NULL */
#define VPUSH(v, x)                                                     \
  do {                                                                  \
    if ((v).n == (v).cap) {                                             \
      int cap_ = (v).cap ? 2 * (v).cap : 8;                             \
      (v).a = xrealloc((v).a, (size_t)cap_ * sizeof *(v).a);            \
      (v).cap = cap_;                                                   \
    }                                                                   \
    (v).a[(v).n] = (x); /* n after x: an x that throws adds nothing */  \
    (v).n++;                                                            \
  } while (0)

typedef struct { char *s; size_t n, cap; } SB;
void sb_puts(SB *b, const char *s);
void sb_printf(SB *b, const char *fmt, ...);

/* Interned-key -> int map. map_put logs the old value so a failed REPL
   input can be rolled back with undo_to. */
typedef struct { const char **keys; int *vals; int cap, n; } Map;
int map_get(Map *m, const char *key); /* -1 if absent */
void map_put(Map *m, const char *key, int val);
int undo_mark(void);
void undo_to(int mark);

_Noreturn void cerror(int line, int col, const char *fmt, ...);
/* A broken invariant in the compiler: reported, then unwound as a compile error, so a host's process goes on.
   FK_TEST_HOOKS builds (libfunk_hooks) call it for the names fkTestBug and fkTestCgenBug. */
_Noreturn void compiler_bug(const char *file, int line);
#define BUG() compiler_bug(__FILE__, __LINE__)
void cwarning(int line, int col, const char *fmt, ...);

/* ---------------------------------------------------------------- tokens */

typedef enum {
  T_EOF, T_VARID, T_CONID, T_VARSYM, T_CONSYM, T_INT, T_FLOAT, T_CHAR, T_STRING,
  T_LPAREN, T_RPAREN, T_LBRACKET, T_RBRACKET, T_COMMA, T_SEMI, T_BACKTICK,
  T_LBRACE, T_RBRACE, T_VLBRACE, T_VRBRACE,
  T_EQ, T_BAR, T_ARROW, T_LAMBDA, T_DCOLON, T_DOTDOT, T_DARROW, T_UNDERSCORE,
  T_CASE, T_OF, T_LET, T_IN, T_WHERE, T_IF, T_THEN, T_ELSE, T_DATA, T_DERIVING,
  T_INFIXL, T_INFIXR, T_INFIX, T_CLASS, T_INSTANCE, T_DO, T_LARROW,
  T_FIELD, /* .name directly after a token: field access or qualified name */
  T_AT,
} TokKind;

typedef struct {
  TokKind k;
  const char *s; /* interned name/operator, or string literal bytes */
  int len;       /* string literal length */
  long long ival;
  double fval;
  int line, col;
  bool bol; /* first token on its line */
  const char *text, *text_end; /* its source */
} Token;

Token *lex(const char *src, size_t len, int *ntok); /* includes layout */
const char *tok_name(TokKind k);

/* ------------------------------------------------------------------- AST */

typedef struct Type Type;
typedef struct Expr Expr;
typedef struct Pat Pat;
typedef struct Bind Bind;
typedef struct Alt Alt;
typedef struct Lambda Lambda;

enum { TE_VAR, TE_CON, TE_FUN, TE_LIST, TE_TUPLE };
typedef struct TypeExpr {
  int k, line, col;
  const char *name;
  int n;
  struct TypeExpr **args;
  const char *pname;    /* TE_FUN: its parameter's name, or NULL (named-args.md) */
  struct Expr *pdefault; /* and its default, or NULL */
  const char *pdefault_text; /* the default's source, for `:t` */
} TypeExpr;

typedef struct {
  int nctx;
  const char **ctx_cls, **ctx; /* constraint i is `ctx_cls[i] ctx[i]` */
  TypeExpr *t;
  int line, col;
} Sig;

enum { P_VAR, P_WILD, P_INT, P_CHAR, P_CON, P_STR, P_AS }; /* P_STR: name holds ival bytes; P_AS: name@args[0] */
#define PAT_BINDS(p) ((p)->k == P_VAR || (p)->k == P_AS)
struct Pat {
  int k, line, col;
  const char *name; /* variable or constructor */
  long long ival;
  int n;
  Pat **args;
  int con;  /* constructor id, set by check */
  int slot; /* frame slot of a variable, set by resolve */
  Type *ty; /* type after inference */
  bool rec; /* C { f = p, ... }: args match fields, until check reorders them */
  const char **fields;
};

typedef struct { Bind **b; int n; bool rec; } Group;

/* Guarded right-hand side. guards[i] == NULL means unconditional.
   If every guard fails, matching falls through to the next alternative. */
typedef struct {
  Group *wg; /* where-bindings, one Group per SCC */
  int nwg;
  int ng;
  Expr **guards, **bodies;
} Rhs;

struct Alt { int np; Pat **pats; Rhs rhs; };

enum { E_VAR, E_CON, E_INT, E_FLOAT, E_CHAR, E_STR, E_APP, E_LAM, E_LET, E_IF, E_CASE, E_ANN,
       E_FIELD,   /* body.name; check lowers it to a case */
       E_RECORD,  /* fn { fields = args }: construction if fn is E_CON, else update */
       E_NAMED }; /* fn .{ fields = args }: check rewrites it to a positional call (named-args.md) */
enum { VK_NONE, VK_LOCAL, VK_FREE, VK_GLOBAL };

struct Expr {
  int k, line, col;
  const char *name; /* VAR/CON name, STR bytes, CASE source file */
  V lit;            /* STR: the String, made once on first evaluation (interpreter) */
  int slen;
  long long ival;
  double fval;
  Type *ty;       /* type after inference; INT: decides Int, Float or fromInt */
  int vk, idx;    /* VAR: resolved location; CON: constructor id */
  bool lazy;      /* VAR: bound to a thunk, forced on load */
  bool global_ref; /* VAR: refers to the global of this name, even if a local shadows it */
  bool own;       /* VAR scrutinee: a matched cons cell is dead and may be reused (reuse.md) */
  struct Pred *preds; /* VAR: class constraints of this instantiation */
  int npreds;
  Lambda *known;  /* VAR bound to a known lambda: direct calls */
  Expr *fn;       /* APP, RECORD */
  int n;
  Expr **args;
  const char **fields; /* RECORD */
  Lambda *lam;    /* LAM */
  Group g;        /* LET */
  Expr *body;     /* LET, ANN, FIELD */
  Expr *cond, *then_, *else_;
  int ns, na;     /* CASE */
  Expr **scruts;
  Alt **alts;
  Sig *sig;       /* ANN */
};

typedef struct { int vk, idx; } FreeSrc; /* where a closure gets a free var */

struct Lambda {
  int n;
  const char **params;
  Type **ptypes; /* parameter types after inference; NULL entries for dictionaries */
  Expr *body;
  int line, col;
  const char *name;
  int id;
  int nslots; /* params occupy slots 0..n-1 */
  int nfree;
  FreeSrc *free;
};

struct Bind {
  const char *name;
  Expr *e;
  Sig *sig;
  int line, col;
  int slot;     /* local frame slot */
  int gidx;     /* global index, for top-level binds */
  Lambda *init; /* top-level value: zero-arity body evaluated once */
  Lambda *thunk; /* local value: zero-arity body evaluated on first use */
  Type *scheme;  /* given type, like a signature (generated bindings) */
  Type *type;    /* inferred or given type, for elaboration */
  Type **skolem; /* rigid copies of scheme variables: pairs generic, copy */
  int nskolem;
  struct Pred *preds; /* constraints generalized at this binding: its dictionary parameters */
  int npreds;
  Expr *orig;    /* overloaded function before elaboration, copied for specializations */
  int orig_globals; /* globals when orig was copied: the definitions its names meant */
  uint32_t linear; /* bit i: parameter i, a list or data, is used at most once on each path (element-reuse.md) */
  bool gain;       /* a copy taking owned parameters can reuse cells, or passes them to one that can */
  uint32_t own_key; /* a copy: each parameter's mode, 2 bits (M_NONE, M_SPINE, M_UNIQUE) */
  struct Bind *own_of; /* a copy: the function copied */
  struct Expr *own_src; /* the body before calls were redirected, for copies */
  struct Bind *from; /* type-class clone: the definition it was cloned from */
  const char *named_field; /* a value in `.{ }`: its field, for messages */
  bool pure, total;  /* no effects; and cannot fail, given such arguments (fusion.md) */
  bool prelude;      /* defined in the prelude */
  bool acts;         /* a `let` statement in `do` whose evaluation can act: evaluated on its line, not lazily */
  bool stmt;         /* bound by a `let` statement in a `do` block */
};

typedef struct {
  const char *name;
  int nfields;
  TypeExpr **fields;
  const char **labels; /* field names, or NULL if positional */
  int line, col;
} ConDecl;
typedef struct {
  const char *name;
  int np;
  const char **params;
  int nc;
  ConDecl *cons;
  int line, col;
  int nderiv;
  const char **derivs;
  int derive_line, derive_col;
} DataDecl;

typedef struct {
  const char *name, *var;
  int nsup;
  const char **sups;
  int nsig;
  const char **names; /* method i is names[i] :: sigs[i] */
  Sig **sigs;
  int ndef;
  Bind **defs; /* default methods */
  int line, col;
  const char *text; /* source, without comments */
} ClassDecl;

typedef struct {
  const char *cls;
  TypeExpr *head;
  Sig *ctx; /* context only; t unused */
  int nb;
  Bind **binds;
  int line, col;
} InstDecl;

/* foreign import ccall "header.h cname" name :: type (ffi.md) */
typedef struct {
  const char *name, *header, *cname;
  Sig *sig;
  int line, col;
  int gidx, arity;
  char cb;     /* "callback" 'c', "queue" 'q': the import is a trampoline */
  bool exported; /* foreign export: the C function cname runs the funk function name */
  bool exact;    /* an export written "exact cname": it and what it calls round each operation */
  Type *xtype;   /* an export's declared type */
  const char *cdef; /* C emitted after the headers: a struct's definition and field checks */
  Strs xheaders;    /* headers it needs besides header: a struct's nested structs' */
  bool pure;   /* written with `->` only */
  FkCode code; /* interpreter: the loaded glue's entry */
} ForeignDecl;

/* foreign struct ["header.h ctype"] T { field ["c.path"] :: type, ... } (realtime.md) */
typedef struct { const char *name, *cpath; TypeExpr *type; } StructField;
typedef struct {
  const char *name, *header, *ctype; /* header and ctype NULL: laid out as C would, by funk */
  StructField *fields;
  int nf, line, col;
} StructDecl;

/* type name params = body; busy while its body is searched for a cycle */
typedef struct {
  const char *name;
  int np;
  const char **params;
  TypeExpr *body;
  int line, col;
  bool busy;
} SynDecl;

/* An import or export list's item: x, (op), T, T(..) or T(A, B) (modules.md). */
typedef struct {
  const char *name;
  bool all;          /* T(..) */
  const char **subs; /* T(A, B) */
  int nsubs, line, col;
} ListItem;
typedef VEC(ListItem) ListItems;

/* import a.b [as q] [(items) | (..)] */
typedef struct {
  const char *path, *qual;
  bool listed, base; /* base: a Haskell base module, Data.List, for which the prelude stands in */
  bool everything;   /* (..): every exported name, unqualified */
  ListItems items;
  int line, col;
} Import;

typedef struct {
  const char *name; /* module name [(items)] where: its header, or NULL */
  int line, col;
  bool exports_listed;
  ListItems exports;
  void *pending; /* parser state between parse_begin and parse_finish */
  Import *imports;
  int nimports;
  Bind **binds;
  int nb;
  DataDecl **datas;
  int nd;
  ClassDecl **classes;
  int ncl;
  InstDecl **insts;
  int ni;
  ForeignDecl **foreigns;
  int nforeign;
  const char **libs; /* foreign library "name" */
  int nlibs;
  StructDecl **structs;
  int nstructs;
  SynDecl **syns;
  int nsyns;
} Module;

Module *parse_module(const char *src, size_t len);
Module *parse_begin(const char *src, size_t len); /* the header and imports only */
void parse_finish(Module *m);                      /* the rest, once the imports are compiled */

/* modules.md: give a module's top-level names its prefix, and imported
   qualifiers theirs. prefix NULL for the program, whose names stay. */
enum { NS_VALUE, NS_TYPE, NS_CON, NS_CLASS };
/* What a module exports, by unprefixed name. A type's namespace functions
   and fields are values named `T.f`; a constructor's parent is its type,
   a method's its class. */
typedef struct { const char *name, *parent; int ns; } Export;
typedef VEC(Export) Exports;
typedef struct { Import *im; const char *prefix; Exports *ex; } ImportInfo;
/* Qualify m, and return what it exports. */
Exports *qualify_module(Module *m, const char *prefix, ImportInfo *imps, int nimps);
/* Qualify a REPL or host input: a value it defines shadows an imported one. */
void qualify_session(Module *m, ImportInfo *imps, int nimps);
bool in_prelude(int ns, const char *name);
/* In `[module.]Type.member`, the '.' before member; NULL for other names. */
const char *ns_dot(const char *name);
Expr *parse_expr_text(const char *src, size_t len, Import *ims, int nims); /* ims: whose qualifiers are joined */
Sig *parse_sig_text(const char *src);
bool is_decl_text(const char *src, size_t len);
char *builtin_instances_src(void);

/* ----------------------------------------------------------------- check */

struct Type {
  int k; /* TY_VAR, TY_CON */
  Type *link;
  int level, id;
  uint64_t cls; /* classes a variable must be an instance of, closed under superclasses */
  bool skolem;
  bool refine; /* a skolem of a binding's own signature: as an effect, it may become Pure */
  int line, col; /* where a constrained variable arose, for ambiguity errors */
  const char *vname; /* signature variable: its name, for messages */
  const char *name;
  int n;
  Type **args;
  struct Type *eff; /* an arrow's effect under FK_EFFECTS: Pure, Eff or a variable (typed-effects.md, E) */
};
enum { TY_VAR, TY_CON };

typedef struct {
  const char *name;
  Type *type; /* scheme: generic vars are quantified */
  int prim;   /* index into fk_prims, or -1 */
  Lambda *lam;
  const char *spec; /* prelude overload with primitives primSPECInt etc. */
  Bind *bind;       /* top-level binding, for specialization */
  int mcls, midx;   /* class method: class and method index, else -1 */
  ForeignDecl *ffi; /* a foreign import */
  Sig *named;       /* its signature, if that names a parameter */
  bool redefined;   /* the name had a definition before: copies keyed by name add the index */
} Global;

typedef struct { const char *name; int arity; Type *scheme; int tydef; const char **labels; } ConDef;
typedef struct { const char *name; int arity, ncons; } TyDef;

typedef struct Pred { Type *t; int cls; } Pred;

typedef struct {
  const char *name;
  uint64_t closure; /* this class and its superclasses */
  int nsup;
  int *sups; /* direct superclasses, stored after the methods */
  int nmeth;
  const char **meths;
  int *arity;
  bool *hasdef;  /* has a default method $def.C.m */
  Type **mtypes; /* method types over `var`, a generic variable in this class */
  Type *var;
  int con; /* dictionary constructor */
  const char *key;  /* names its globals: C, or C#2 for a session's second C */
  const char *text; /* its source, to tell a reload from a change */
} ClassDef;

typedef struct {
  int cls;
  const char *tycon;
  int arity;
  Type **vars; /* generic head variables; vars[i]->cls is the context */
  int dict;    /* global holding the dictionary or the function building it */
  int line, col;
  bool session; /* the program's or a REPL input's: a later input may replace it */
} InstDef;

/* What a chunk adds to the session, to undo on an error (check.c). */
typedef struct {
  int undo, globals, condefs, tydefs, classes, insts, cstructs;
  uint64_t num_bit, float_bit, string_bit;
  int num_class, float_class, string_class, exports, lambdas, clones_from;
} ChunkMark;
ChunkMark chunk_mark(void);
void chunk_undo(const ChunkMark *k);

/* Dictionaries, selectors: bindings built after inference. mark: the session
   before the chunk, to undo it if installing it fails. */
typedef struct { Group *groups; int ng; Bind **raw; int nraw; ChunkMark mark; } Chunk;
typedef VEC(ForeignDecl *) Foreigns;
typedef VEC(Bind *) Binds;

void compiler_init(void);
/* A chunk's passes, in order (pipeline.c); false after a compile error, with the chunk undone. */
bool compile_chunk(Module *m, Chunk *out);
/* Declarations registered and inferred: the groups in evaluation order.
   raw gets generated bindings that are not inferred; first_inst, the chunk's first instance. */
Group *check_chunk(Module *m, Binds *raw, int *first_inst, int *ng);
void check_late(Module *m); /* after resolve: exports' code, coverage warnings */
void elab_abort(void); /* a compile error left the passes after inference unfinished */
const char *infer_type_text(Expr *e);
int global_lookup(const char *name);
void global_alias(const char *name, int gidx);
void pin_globals(Expr *e, int limit);
Type *repr(Type *t);
const char *type_str(Type *t);
const char *type_key(Type *t); /* type_str, a redefined type by its internal name */
bool type_acts(Type *t); /* an arrow of t is `->>` */
int preds_of(Type *scheme, Pred **out);
InstDef *find_inst(int cls, const char *tycon);
Type *tcon_new(const char *name, int n, Type **args);

/* ---------------------------------------------------------- elaboration */

void check_types(Bind **bs, int n, const char *pass); /* report expressions without a type after pass (FK_CHECK_TYPES) */
int global_add(const char *name, Type *t, Lambda *lam);
void elab_bind(Bind *b);
void elab_default_value(Bind *b);
Bind *dict_bind(InstDef *in);
Expr *copy_expr(Expr *e);
void ho_begin(void); /* a chunk's copies are bounded, not the session's */
void ho_specialize(Bind **bs, int n); /* copies made go to `specialized` */
void lift_locals(Bind **bs, int n);   /* lifted functions go to `specialized` */
void reuse_cells(Bind **bs, int n, Bind **cs, int nc); /* copies go to `specialized` */
int fuse_lists(Bind **all, int n); /* moves the changed bindings to the front; returns their count */
bool case_covers(Expr *e, bool otherwise_true); /* exhaustive, guards included; before resolve */

/* --------------------------------------------------------------- backends */

void resolve_top(Bind *b);
/* Would resolve make b, of group g, a thunk, forced at its first use? kind(env, name):
   0 not a local, 1 a local, 2 a local thunk. */
bool resolve_thunk(Group *g, Bind *b, int (*kind)(void *env, const char *name), void *env);
const char *prim_cname(int i);
/* prims.def's kind. May the call e of primitive p fail? With e NULL, may some call?
   prim_cheap: no effect, constant time, and total but for prim_fails's literal cases. */
bool prim_fails(int p, Expr *e);
bool prim_cheap(int p);

void interp_install(Chunk *c);
void interp_truncate(int n); /* globals from n on are gone: a chunk was undone after installing */
V interp_global(int gidx);

char *cgen_program(Chunk *chunks, int nchunks);
char *ffi_compile_kernels(const char *src, const char **err); /* src, from cgen_kernels, as a cached library: its path; NULL and *err on error */
char *cgen_kernels(Chunk *chunks, int nchunks, const char **err); /* the exports alone, without the runtime; NULL and *err on error */

extern const char fk_rt_src[];
extern const char fk_rth_src[]; /* rt.h, for the interpreter's foreign glue */

/* ffi.c: foreign imports */
char *ffi_glue(ForeignDecl **fs, int n, bool exported); /* the C wrappers fk_ffi_GIDX */
char *ffi_headers(ForeignDecl **fs, int n);             /* their #includes and foreign struct definitions */
void ffi_provide(const char *name, void *addr);          /* libfunk.h, funk_provide */
const char *ffi_param_type(Type *t);                    /* NULL if t cannot be passed to C */
int ffi_kind(Type *t);                                  /* 'i' held as Int, 'f' as Float, 'c', 'b', 'v' (); 0 */
const char *cgen_alloc_free(Lambda *L);                 /* NULL, or why compiled L may allocate, with where */
typedef struct { const char *name, *ctype; char kind; int width; } FfiType; /* width: bytes, negative if unsigned */
extern const FfiType ffi_types[];
extern const int ffi_ntypes;
void ffi_load(ForeignDecl **fs, int n);                 /* interpreter: linked glue, else compile, cache, load; sets each code; reorders fs */
void ffi_link(uint64_t key, FkCode code);               /* funk_glue */
char *ffi_linked_glue(ForeignDecl **fs, int n);         /* funk_emit_glue */
extern const char fk_prelude_src[];

/* The compiler's state its files share, one per session (embedding.md,
   phase 2); each file keeps its own in a struct of its own, ST there. The
   session reaches them through FkShared's cc (rt.h), on its own thread. */
enum { CC_SHARED, CC_UTIL, CC_PARSE, CC_RESOLVE, CC_CHECK, CC_ELAB, CC_FUSE, CC_CGEN, CC_INTERP, CC_FFI, CC_DRIVER, CC_N };
_Static_assert(CC_N <= FK_NCC, "FkShared's cc is too small");
typedef struct { int line, seq; const char *text; } OptNote; /* funk_opt_report's: a line of the program's file */
typedef struct {
  const char *cur_file;
  jmp_buf *cerr_jmp;
  bool cerr_quiet; /* suppress error messages (REPL probes) */
  bool interactive; /* a funk_eval input: top-level values generalize, as at GHCi's prompt */
  int chunk_globals; /* globals before the chunk being compiled */
  Strs sealed_types, hidden_types; /* prefix.T: fields not exported; the type not exported at all */
  int clones_from; /* globals before it are not reused as clones: an instance was replaced */
  const char *cur_module; /* the module being checked: its prefix, or NULL for the program */
  Strs ffi_libs; /* libraries named by `foreign library`, in all chunks so far */
  Strs ffi_cc_args; /* -I, -l and -L given to funk run or repl */
  Foreigns ffi_exports; /* foreign exports of all chunks so far */
  VEC(Global) globals;
  VEC(ConDef) condefs;
  VEC(TyDef) tydefs;
  VEC(Lambda *) all_lambdas;
  VEC(ClassDef) classes;
  VEC(InstDef) insts;
  int num_class;
  int float_class;
  int string_class;
  Type *dict_type; /* type of dictionary arguments: represented as V */
  VEC(Bind *) specialized; /* clones made by elab_bind, to install */
  bool opt_report; /* funk_opt_report: fusion and cgen add notes */
  VEC(OptNote) opt_notes;
} CompilerShared;
#define CS ((CompilerShared *)fk_here()->cc[CC_SHARED])
void *shared_state_new(void);
void *util_state_new(void);
void *parse_state_new(void);
void *resolve_state_new(void);
void *check_state_new(void);
void *elab_state_new(void);
void *fuse_state_new(void);
void *cgen_state_new(void);
void *interp_state_new(void);
void *ffi_state_new(void);
void *driver_state_new(void);

#endif
