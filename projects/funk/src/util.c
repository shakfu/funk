#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/wait.h>

#include "funk.h"

extern char **environ;

/* The compiler's memory: each block is on its session's list, so the
   session's end frees what is left (compiler_free_all). A header per block,
   16 bytes, keeps malloc's alignment; an arena would need one too, for
   xrealloc's old size, and could not free. */
typedef struct Block {
  struct Block *prev, *next;
} Block;
_Static_assert(sizeof(Block) == 16, "a block's data stays 16-byte aligned");
#define BLOCKS (*(Block **)&fk_here()->cc_blocks)

static void *track(Block *b) {
  if (!b) fk_fatal("out of memory");
  b->prev = NULL;
  b->next = BLOCKS;
  if (b->next) b->next->prev = b;
  BLOCKS = b;
  return b + 1;
}

static void untrack(Block *b) {
  if (b->prev) b->prev->next = b->next;
  else BLOCKS = b->next;
  if (b->next) b->next->prev = b->prev;
}

/* A runaway pass reaches 4 GiB/s, too fast for a timeout. Going over is a
   compile error, so a REPL or plugin session survives; what was allocated
   stays until the session ends. Counts bytes allocated, not live. */
void compile_budget(bool on) {
  const char *s = on ? getenv("FK_COMPILE_LIMIT") : NULL;
  fk_here()->cc_budget = !on ? 0 : s ? strtoull(s, NULL, 10) : (size_t)2 << 30;
}

static void charge(size_t n) {
  size_t *left = &fk_here()->cc_budget;
  if (!*left) return;
  if (n >= *left) {
    *left = 0;
    cerror(0, 0, "the compiler exceeded its memory limit (FK_COMPILE_LIMIT, default 2 GiB)");
  }
  *left -= n;
}

void *xmalloc(size_t n) {
  charge(n);
  return track(malloc(sizeof(Block) + n));
}

void *xcalloc(size_t n, size_t size) {
  if (size && n > (SIZE_MAX - sizeof(Block)) / size) fk_fatal("out of memory");
  charge(n * size);
  return track(calloc(1, sizeof(Block) + n * size));
}

void *xrealloc(void *p, size_t n) {
  if (!p) return xmalloc(n);
  charge(n);
  Block *b = (Block *)p - 1;
  untrack(b);
  return track(realloc(b, sizeof(Block) + n));
}

void xfree(void *p) {
  if (!p) return;
  Block *b = (Block *)p - 1;
  untrack(b);
  free(b);
}

void compiler_free_all(void) {
  for (Block *b = BLOCKS, *next; b; b = next) {
    next = b->next;
    free(b);
  }
  BLOCKS = NULL;
}

static char *vxsprintf(const char *fmt, va_list ap) {
  va_list ap2;
  va_copy(ap2, ap);
  int n = vsnprintf(NULL, 0, fmt, ap2);
  va_end(ap2);
  char *s = xmalloc((size_t)n + 1);
  vsnprintf(s, (size_t)n + 1, fmt, ap);
  return s;
}

char *xsprintf(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char *s = vxsprintf(fmt, ap);
  va_end(ap);
  return s;
}

char *read_file(const char *path, size_t *len) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  SB b = {0};
  char buf[4096];
  size_t n;
  sb_puts(&b, "");
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
    if (b.n + n + 1 > b.cap) {
      b.cap = (b.n + n + 1) * 2;
      b.s = xrealloc(b.s, b.cap);
    }
    memcpy(b.s + b.n, buf, n);
    b.n += n;
    b.s[b.n] = 0;
  }
  fclose(f);
  *len = b.n;
  return b.s;
}

/* ------------------------------------------------------------- interning */

typedef struct { Map *m; const char *key; int old; } Undo;

/* util.c's state, one per session (embedding.md, phase 2) */
typedef struct {
  const char **itab;
  size_t icap, icount;
  VEC(Undo) undo_log;
} UtilState;
static const UtilState util_init = {0};
#define ST ((UtilState *)fk_here()->cc[CC_UTIL])

void *util_state_new(void) {
  UtilState *s = malloc(sizeof *s);
  if (!s) fk_fatal("out of memory");
  *s = util_init;
  return s;
}


static uint64_t hash(const char *s, size_t n) {
  uint64_t h = 1469598103934665603ull;
  for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 1099511628211ull;
  return h;
}

const char *intern_n(const char *s, size_t n) {
  if (ST->icount * 2 >= ST->icap) {
    size_t ncap = ST->icap ? ST->icap * 2 : 1024;
    const char **nt = xcalloc(ncap, sizeof *nt);
    for (size_t i = 0; i < ST->icap; i++)
      if (ST->itab[i]) {
        size_t j = hash(ST->itab[i], strlen(ST->itab[i])) & (ncap - 1);
        while (nt[j]) j = (j + 1) & (ncap - 1);
        nt[j] = ST->itab[i];
      }
    xfree(ST->itab);
    ST->itab = nt;
    ST->icap = ncap;
  }
  size_t j = hash(s, n) & (ST->icap - 1);
  while (ST->itab[j]) {
    if (strlen(ST->itab[j]) == n && memcmp(ST->itab[j], s, n) == 0) return ST->itab[j];
    j = (j + 1) & (ST->icap - 1);
  }
  char *p = xmalloc(n + 1);
  memcpy(p, s, n);
  p[n] = 0;
  ST->itab[j] = p;
  ST->icount++;
  return p;
}

const char *intern(const char *s) { return intern_n(s, strlen(s)); }

const char *shown_name(const char *s) {
  if (!s || strncmp(s, "$m.", 3)) return s;
  const char *ty = strchr(s + 3, '.'), *meth = strrchr(s, '.');
  if (!ty || meth <= ty) return s;
  return intern(xsprintf("%s@%.*s", meth + 1, (int)(meth - ty - 1), ty + 1));
}

const char *base_name(const char *name) { return intern_n(name, strcspn(name, "@{</")); }

void opt_note(int line, const char *fmt, ...) {
  if (!CS->opt_report) return;
  va_list ap;
  va_start(ap, fmt);
  VPUSH(CS->opt_notes, ((OptNote){line, CS->opt_notes.n, vxsprintf(fmt, ap)}));
  va_end(ap);
}

/* ----------------------------------------------------------- string buf */

void sb_puts(SB *b, const char *s) {
  size_t n = strlen(s);
  if (b->n + n + 1 > b->cap) {
    size_t cap = (b->n + n + 1) * 2;
    b->s = xrealloc(b->s, cap);
    b->cap = cap;
  }
  memcpy(b->s + b->n, s, n + 1);
  b->n += n;
}

void sb_printf(SB *b, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char *s = vxsprintf(fmt, ap);
  va_end(ap);
  sb_puts(b, s);
  xfree(s);
}

/* ------------------------------------------------------------------- map */

static int map_slot(Map *m, const char *key) {
  size_t j = ((uintptr_t)key >> 3) & (size_t)(m->cap - 1);
  while (m->keys[j] && m->keys[j] != key) j = (j + 1) & (size_t)(m->cap - 1);
  return (int)j;
}

int map_get(Map *m, const char *key) {
  if (!m->cap) return -1;
  int j = map_slot(m, key);
  return m->keys[j] ? m->vals[j] : -1;
}

static void map_set(Map *m, const char *key, int val) {
  if (m->n * 2 >= m->cap) {
    Map nm = {xcalloc((size_t)(m->cap ? 2 * m->cap : 256), sizeof(char *)), NULL,
              m->cap ? 2 * m->cap : 256, 0};
    nm.vals = xcalloc((size_t)nm.cap, sizeof(int));
    for (int i = 0; i < m->cap; i++)
      if (m->keys[i]) {
        int j = map_slot(&nm, m->keys[i]);
        nm.keys[j] = m->keys[i];
        nm.vals[j] = m->vals[i];
        nm.n++;
      }
    xfree(m->keys);
    xfree(m->vals);
    *m = nm;
  }
  int j = map_slot(m, key);
  if (!m->keys[j]) { m->keys[j] = key; m->n++; }
  m->vals[j] = val;
}

void map_put(Map *m, const char *key, int val) {
  VPUSH(ST->undo_log, ((Undo){m, key, map_get(m, key)}));
  map_set(m, key, val);
}

int undo_mark(void) { return ST->undo_log.n; }

void undo_to(int mark) {
  while (ST->undo_log.n > mark) {
    Undo u = ST->undo_log.a[--ST->undo_log.n];
    map_set(u.m, u.key, u.old); /* -1 reads back as absent */
  }
}

/* ---------------------------------------------------------------- errors */


_Noreturn void cerror(int line, int col, const char *fmt, ...) {
  va_list ap;
  if (CS->cerr_quiet && CS->cerr_jmp) {
    fk_unwinding();
    longjmp(*CS->cerr_jmp, 1);
  }
  char *prefix = xsprintf("%s:%d:%d: error: ", CS->cur_file, line, col);
  va_start(ap, fmt);
  fk_vreport(FK_DIAG_ERROR, CS->cur_file, line, col, prefix, fmt, ap);
  va_end(ap);
  xfree(prefix);
  if (CS->cerr_jmp) {
    fk_unwinding();
    longjmp(*CS->cerr_jmp, 1);
  }
  exit(1);
}

_Noreturn void compiler_bug(const char *file, int line) {
  const char *base = strrchr(file, '/');
  fk_report(FK_DIAG_ERROR, NULL, 0, 0, "funk: ", "internal compiler error at %s:%d", base ? base + 1 : file, line);
  CS->cerr_quiet = false; /* reported above */
  if (CS->cerr_jmp) {
    fk_unwinding();
    longjmp(*CS->cerr_jmp, 1);
  }
  fk_fatal("internal compiler error");
}

void cwarning(int line, int col, const char *fmt, ...) {
  va_list ap;
  char *prefix = xsprintf("%s:%d:%d: warning: ", CS->cur_file, line, col);
  va_start(ap, fmt);
  fk_vreport(FK_DIAG_WARNING, CS->cur_file, line, col, prefix, fmt, ap);
  va_end(ap);
  xfree(prefix);
}

Argv cc_argv(void) {
  const char *cc = getenv("CC");
  Argv a = {0};
  char *rest;
  for (char *w = strtok_r(xsprintf("%s", cc && *cc ? cc : "cc"), " ", &rest); w; w = strtok_r(NULL, " ", &rest)) VPUSH(a, w);
  return a;
}

int spawn_wait(Argv *a) { return spawn_wait_err(a, NULL); }

int spawn_wait_err(Argv *a, const char *err) {
  fk_ffi_enter(); /* posix_spawnp and waitpid write into this frame */
  VPUSH(*a, NULL);
  pid_t pid;
  posix_spawn_file_actions_t acts;
  posix_spawn_file_actions_init(&acts);
  if (err) posix_spawn_file_actions_addopen(&acts, 2, err, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  int failed = posix_spawnp(&pid, a->a[0], &acts, NULL, a->a, environ);
  posix_spawn_file_actions_destroy(&acts);
  if (failed) return -1;
  int status;
  pid_t r;
  while ((r = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
  return r == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
