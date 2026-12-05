/* resolve.c -- closure conversion shared by the interpreter and cgen.

   Every lambda owns a flat frame: params in slots 0..n-1, then one slot
   per let/where/pattern variable in its body. A variable from an enclosing
   lambda becomes a free variable, copied into the closure when it is
   created; intermediate lambdas capture it too. Frames therefore never
   outlive their call, so both backends keep them on the C stack.

   A non-recursive local binding becomes a thunk: its body is a
   zero-parameter lambda, and references to it force the thunk. Right sides
   that are safe to evaluate early are evaluated where they are bound
   instead (`eager`): the difference cannot be observed, and the thunk
   costs an allocation per binding. */
#include "funk.h"

typedef struct { void *owner; int slot; FreeSrc src; } Cap;
typedef struct Fn { Lambda *lam; struct Fn *parent; int nslots; VEC(Cap) free; } Fn;
typedef struct Scope {
  const char *name;
  Fn *fn;
  int slot;
  Lambda *known;
  bool lazy;
  struct Scope *next;
} Scope;

typedef VEC(struct { Bind *b; char v; }) Memo; /* v: 1 checking, 2 eager, 3 not */

/* resolve.c's state, one per session (embedding.md, phase 2) */
typedef struct {
  int lam_counter;
  Memo eager_fn_memo;
  Memo early_memo; /* resolve_thunk's, before later passes change bodies */
  bool early;
} ResolveState;
static const ResolveState resolve_init = {0};
#define ST ((ResolveState *)fk_here()->cc[CC_RESOLVE])

void *resolve_state_new(void) {
  ResolveState *s = malloc(sizeof *s);
  if (!s) fk_fatal("out of memory");
  *s = resolve_init;
  return s;
}


static Scope *push(Scope *sc, const char *name, Fn *fn, int slot, Lambda *known, bool lazy) {
  Scope *s = NEW(Scope);
  *s = (Scope){name, fn, slot, known, lazy, sc};
  return s;
}

static FreeSrc capture(Fn *f, Fn *owner, int slot) {
  if (f == owner) return (FreeSrc){VK_LOCAL, slot};
  for (int i = 0; i < f->free.n; i++)
    if (f->free.a[i].owner == owner && f->free.a[i].slot == slot) return (FreeSrc){VK_FREE, i};
  FreeSrc src = capture(f->parent, owner, slot);
  VPUSH(f->free, ((Cap){owner, slot, src}));
  return (FreeSrc){VK_FREE, f->free.n - 1};
}

static void expr(Expr *e, Fn *f, Scope *sc);
static void lambda(Lambda *L, Fn *parent, Scope *sc);

/* A name's kind where e is checked: not a local, a local, or a local thunk. */
enum { LK_GLOBAL, LK_LOCAL, LK_THUNK };
typedef int (*LocalKind)(void *env, const char *name);
static bool eager_in(Expr *e, LocalKind kind, void *env);

static int scope_kind(void *env, const char *name) {
  for (Scope *s = env; s; s = s->next)
    if (s->name == name) return s->lazy ? LK_THUNK : LK_LOCAL;
  return LK_GLOBAL;
}

static bool eager(Expr *e, Scope *sc) { return eager_in(e, scope_kind, sc); }

/* A full call of global g is eager when g's body is, under its parameters,
   which are values: `max` at Int. Recursion, direct or not, might not
   terminate, so a function being checked counts as not eager. Keyed by the
   Bind, since a failed REPL chunk frees its global indices for reuse. */
static bool eager_fn(int g) {
  Bind *b = CS->globals.a[g].bind;
  if (!b || b->e->k != E_LAM) return false;
  Memo *memo = ST->early ? &ST->early_memo : &ST->eager_fn_memo;
  while (memo->n <= g) VPUSH(*memo, ((__typeof__(*memo->a)){NULL, 0}));
  if (memo->a[g].b == b && memo->a[g].v) return memo->a[g].v == 2;
  memo->a[g].b = b;
  memo->a[g].v = 1;
  Lambda *L = b->e->lam;
  Scope *sc = NULL; /* parameters are values; a call of one is unknown */
  for (int i = 0; i < L->n; i++) sc = push(sc, L->params[i], NULL, i, NULL, false);
  bool ok = eager(L->body, sc);
  memo = ST->early ? &ST->early_memo : &ST->eager_fn_memo; /* eager may have grown it */
  memo->a[g].v = ok ? 2 : 3;
  return ok;
}

/* Can e be evaluated now instead of at its first use, with no way to tell?
   It must terminate, cannot fail and has no effect: literals, constructors,
   lambdas, variables already evaluated, total primitives, full calls of
   global functions whose bodies are such expressions (eager_fn), and `if`
   over them. */
static bool eager_in(Expr *e, LocalKind kind, void *env) {
  switch (e->k) {
  case E_LAM: case E_CON: case E_INT: case E_FLOAT: case E_CHAR: case E_STR: return true;
  case E_VAR: return kind(env, e->name) != LK_THUNK; /* forcing a thunk may fail; a global is evaluated before its users */
  case E_ANN: return eager_in(e->body, kind, env);
  case E_IF: return eager_in(e->cond, kind, env) && eager_in(e->then_, kind, env) && eager_in(e->else_, kind, env);
  case E_APP: {
    for (int i = 0; i < e->n; i++)
      if (!eager_in(e->args[i], kind, env)) return false;
    if (e->fn->k == E_CON) return e->n <= fk_cons[e->fn->idx].arity;
    if (e->fn->k != E_VAR) return false;
    if (kind(env, e->fn->name) != LK_GLOBAL) return false; /* a local function */
    int g = global_lookup(e->fn->name);
    int p = g >= 0 ? CS->globals.a[g].prim : -1;
    if (p < 0) return g >= 0 && CS->globals.a[g].bind && CS->globals.a[g].bind->e->k == E_LAM &&
                      e->n == CS->globals.a[g].bind->e->lam->n && eager_fn(g);
    if (e->n != fk_prims[p].arity) return false;
    return prim_cheap(p) && !prim_fails(p, e);
  }
  default: return false;
  }
}

/* Called by the passes before resolve, on bodies those passes still change: its memo is
   cleared each call, so an answer for an earlier form does not reach resolve's. */
bool resolve_thunk(Group *g, Bind *b, int (*kind)(void *env, const char *name), void *env) {
  if (g->rec || b->acts) return false;
  if (kind == scope_kind) return !eager_in(b->e, kind, env);
  ST->early = true;
  ST->early_memo.n = 0;
  bool lazy = !eager_in(b->e, kind, env);
  ST->early = false;
  return lazy;
}

static Scope *group(Group *g, Fn *f, Scope *sc) {
  for (int i = 0; i < g->n; i++) {
    Bind *b = g->b[i];
    b->slot = f->nslots++;
    if (resolve_thunk(g, b, scope_kind, sc)) { /* an effectful binding runs where it is bound */
      Lambda *L = NEW(Lambda);
      L->body = b->e;
      L->line = b->line;
      L->col = b->col;
      L->name = b->name;
      b->thunk = L;
    }
    sc = push(sc, b->name, f, b->slot, b->e->k == E_LAM ? b->e->lam : NULL, b->thunk != NULL);
  }
  for (int i = 0; i < g->n; i++) {
    if (g->b[i]->thunk) lambda(g->b[i]->thunk, f, sc);
    else expr(g->b[i]->e, f, sc);
  }
  return sc;
}

static Scope *pat(Pat *p, Fn *f, Scope *sc) {
  if (p->k == P_VAR) {
    p->slot = f->nslots++;
    return push(sc, p->name, f, p->slot, NULL, false);
  }
  for (int i = 0; i < p->n; i++) sc = pat(p->args[i], f, sc);
  return sc;
}

static void expr(Expr *e, Fn *f, Scope *sc) {
  switch (e->k) {
  case E_VAR: {
    for (Scope *s = e->global_ref ? NULL : sc; s; s = s->next)
      if (s->name == e->name) {
        FreeSrc src = capture(f, s->fn, s->slot);
        e->vk = src.vk;
        e->idx = src.idx;
        e->known = s->known;
        e->lazy = s->lazy;
        return;
      }
    e->vk = VK_GLOBAL;
    e->idx = global_lookup(e->name);
    e->known = CS->globals.a[e->idx].lam;
    return;
  }
  case E_INT: {
    Type *t = repr(e->ty);
    if (t->k == TY_CON && strcmp(t->name, "Float") == 0) {
      e->k = E_FLOAT;
      e->fval = (double)e->ival;
    }
    return;
  }
  case E_APP:
    expr(e->fn, f, sc);
    for (int i = 0; i < e->n; i++) expr(e->args[i], f, sc);
    return;
  case E_LAM: lambda(e->lam, f, sc); return;
  case E_LET: expr(e->body, f, group(&e->g, f, sc)); return;
  case E_IF:
    expr(e->cond, f, sc);
    expr(e->then_, f, sc);
    expr(e->else_, f, sc);
    return;
  case E_CASE:
    for (int i = 0; i < e->ns; i++) expr(e->scruts[i], f, sc);
    for (int a = 0; a < e->na; a++) {
      Alt *alt = e->alts[a];
      Scope *s = sc;
      for (int i = 0; i < alt->np; i++) s = pat(alt->pats[i], f, s);
      for (int i = 0; i < alt->rhs.nwg; i++) s = group(&alt->rhs.wg[i], f, s);
      for (int i = 0; i < alt->rhs.ng; i++) {
        if (alt->rhs.guards[i]) expr(alt->rhs.guards[i], f, s);
        expr(alt->rhs.bodies[i], f, s);
      }
    }
    return;
  case E_ANN: expr(e->body, f, sc); return;
  default: return;
  }
}

static void lambda(Lambda *L, Fn *parent, Scope *sc) {
  Fn fn = {L, parent, L->n, {0}};
  L->id = ST->lam_counter++;
  VPUSH(CS->all_lambdas, L);
  for (int i = 0; i < L->n; i++) sc = push(sc, L->params[i], &fn, i, NULL, false);
  expr(L->body, &fn, sc);
  L->nslots = fn.nslots;
  L->nfree = fn.free.n;
  L->free = xmalloc((size_t)fn.free.n * sizeof *L->free + 1);
  for (int i = 0; i < fn.free.n; i++) L->free[i] = fn.free.a[i].src;
  xfree(fn.free.a);
}

void resolve_top(Bind *b) {
  if (b->e->k == E_LAM) {
    lambda(b->e->lam, NULL, NULL);
    return;
  }
  Lambda *L = NEW(Lambda);
  L->body = b->e;
  L->line = b->line;
  L->col = b->col;
  L->name = b->name;
  b->init = L;
  lambda(L, NULL, NULL);
}
