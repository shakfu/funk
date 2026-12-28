/* input.h -- what funk's REPL and funk-live share: lines gathered into
   inputs, and the files installed beside the program.

   An input is one line, and the lines after it that continue it:
   - indented ones;
   - at column 1, a comment, a closing bracket or comma while a bracket is
     open, and the definition after its signature;
   - at a terminal, whatever is typed after an unfinished line, up to a
     blank one. `do`, `of`, `where` and `let` begin a block, which a blank
     line ends.
   Between `:{` and `:}` lines are taken as they are. An operator line that
   comes after its input was already returned, as a slow typist's `  # gain
   0.8`, returns that input again with the line added. */
#ifndef FUNK_INPUT_H
#define FUNK_INPUT_H
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

enum { INPUT_WAIT_MS = 30 }; /* for the rest of a paste, or of an editor's send */

static void *input_alloc(void *p, size_t n) {
  if (!(p = realloc(p, n))) {
    fputs("out of memory\n", stderr);
    exit(1);
  }
  return p;
}

/* a, a newline and b, in place of a. */
static char *input_join(char *a, const char *b) {
  size_t n = a ? strlen(a) : 0, m = strlen(b);
  a = input_alloc(a, n + m + 2);
  if (n) a[n++] = '\n';
  memcpy(a + n, b, m + 1);
  return a;
}

/* ------------------------------------------------------------------ shape */

typedef struct {
  int depth;    /* brackets left open */
  bool opens;   /* ends in a word that begins a block */
  bool operand; /* ends in an operator, or in `then` or the like */
  bool decl;    /* declares: `=` before any expression keyword, or a word like `data` */
  bool sig;     /* `name :: type` alone */
  bool empty;   /* comments only */
} InputShape;

static bool input_in(const char *const *words, const char *s, size_t n) {
  for (; *words; words++)
    if (strlen(*words) == n && !memcmp(*words, s, n)) return true;
  return false;
}

static bool input_ident(int c) { return isalnum((unsigned char)c) || c == '_' || c == '\''; }
static bool input_symbol(int c) { return c && strchr("!#$%&*+./<=>?@\\^|-~:", c); }

static InputShape input_shape(const char *s) {
  static const char *const openers[] = {"do", "of", "where", "let", NULL}, *const wants[] = {"then", "else", "in", "if", "case", NULL},
             *const exprs[] = {"let", "case", "if", "of", "do", NULL},
             *const decls[] = {"data", "type", "newtype", "class", "instance", "infixl", "infixr", "infix", "foreign", "import", NULL};
  InputShape r = {.empty = true};
  bool expr = false, tick = false, colons = false;
  while (*s) {
    if (isspace((unsigned char)*s)) { s++; continue; }
    if (s[0] == '{' && s[1] == '-') {
      int d = 0;
      do {
        if (s[0] == '{' && s[1] == '-') d++, s += 2;
        else if (s[0] == '-' && s[1] == '}') d--, s += 2;
        else s++;
      } while (d && *s);
      r.depth += d; /* a comment left open */
      continue;
    }
    size_t n = 1;
    if (input_symbol(*s)) {
      while (input_symbol(s[n])) n++;
      if (strspn(s, "-") >= n && n > 1) { s += strcspn(s, "\n"); continue; }
    }
    bool first = r.empty;
    r.empty = r.opens = r.operand = false;
    if (*s == '"') {
      while (s[n] && s[n] != '"' && s[n] != '\n') n += s[n] == '\\' && s[n + 1] ? 2 : 1;
      if (s[n] == '"') n++;
    } else if (*s == '\'') {
      while (s[n] && s[n] != '\'' && s[n] != '\n') n += s[n] == '\\' && s[n + 1] ? 2 : 1;
      if (s[n] == '\'') n++;
    } else if (input_ident(*s)) {
      while (input_ident(s[n])) n++;
      r.opens = input_in(openers, s, n);
      r.operand = input_in(wants, s, n);
      if (first && input_in(decls, s, n) && isspace((unsigned char)s[n])) r.decl = expr = true;
      if (input_in(exprs, s, n)) expr = true;
    } else if (input_symbol(*s)) {
      r.operand = true;
      if (n == 1 && *s == '\\') expr = true;
      if (n == 1 && *s == '=' && !r.depth && !expr) r.decl = true;
      if (n == 2 && *s == ':' && !r.depth && !expr) colons = true;
    } else if (*s == '`') {
      tick = !tick;
      r.operand = !tick;
    } else if (strchr("([{", *s)) {
      r.depth++;
    } else if (strchr(")]}", *s)) {
      if (r.depth) r.depth--;
    }
    s += n;
  }
  r.sig = colons && !r.decl && !expr;
  return r;
}

static bool input_blank(const char *line) { return !line[strspn(line, " \t")]; }

/* Do a and b begin with the same name? */
static bool input_same_name(const char *a, const char *b) {
  size_t n = 0;
  while (input_ident(a[n])) n++;
  return n && !strncmp(a, b, n) && !input_ident(b[n]);
}

/* Is line, not blank, more of text? */
static bool input_continues(const char *text, const char *line) {
  if (*line == ' ' || *line == '\t' || !strncmp(line, "--", 2)) return true;
  InputShape s = input_shape(text);
  if (s.depth && strchr(")]},", *line)) return true;
  return s.sig && input_same_name(text, line) && input_shape(line).decl;
}

/* Is line more of text though text was complete, and has been returned? */
static bool input_resumes(const char *text, const char *line) {
  const char *s = line + strspn(line, " \t");
  if (s > line) return strchr("#$%&*+./<=>?^|", *s) || (!strncmp(s, "where", 5) && !input_ident(s[5]));
  return *line != '-' && input_continues(text, line);
}

/* text with line added; one at column 1 is indented, as layout needs,
   unless it is a comment or a definition after its signature. */
static char *input_add(char *text, const char *line, bool definition) {
  if (*line == ' ' || *line == '\t' || !strncmp(line, "--", 2) || definition) return input_join(text, line);
  text = input_join(text, " ");
  text = input_alloc(text, strlen(text) + strlen(line) + 1);
  return strcat(text, line);
}

/* ------------------------------------------------------------------ lines */

typedef struct {
  int fd;
  const char *prompt; /* before each input, or NULL */
  bool tty, eof;
  char *buf;
  size_t n, cap;
  char *held; /* a line read, not yet used */
  char *last; /* the input last returned */
} InputLines;

/* Is a whole line, or the end, there within ms (-1: wait)? Then it is held, unless at the end. */
static bool input_ready(InputLines *l, int ms) {
  for (;;) {
    if (l->held) return true;
    char *nl = l->n ? memchr(l->buf, '\n', l->n) : NULL;
    if (nl || (l->eof && l->n)) {
      size_t n = nl ? (size_t)(nl - l->buf) : l->n, used = n + (nl != NULL);
      l->held = input_alloc(NULL, n + 1);
      memcpy(l->held, l->buf, n);
      l->held[n] = 0;
      if (n && l->held[n - 1] == '\r') l->held[n - 1] = 0;
      l->n -= used;
      memmove(l->buf, l->buf + used, l->n);
      return true;
    }
    if (l->eof) return ms < 0;
    struct pollfd p = {l->fd, POLLIN, 0};
    int k = ms < 0 ? 1 : poll(&p, 1, ms);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return false;
    if (l->cap - l->n < 4096) l->buf = input_alloc(l->buf, l->cap = l->cap * 2 + 8192);
    ssize_t got = read(l->fd, l->buf + l->n, 4096);
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) l->eof = true;
    else l->n += (size_t)got;
  }
}

/* The next line, waited for; NULL at the end. */
static char *input_line(InputLines *l) {
  input_ready(l, -1);
  char *s = l->held;
  l->held = NULL;
  return s;
}

static void input_prompt(const char *s) {
  if (!s) return;
  fputs(s, stdout);
  fflush(stdout);
}

/* The next input or `:` command, to free; NULL at the end. */
static inline char *input_next(InputLines *l) {
  char *text;
  for (;; free(text)) {
    input_prompt(l->prompt);
    if (!(text = input_line(l))) return NULL;
    const char *s = text + strspn(text, " \t");
    if (*s && strncmp(s, "--", 2)) break;
    if (*s) continue;
    free(l->last);
    l->last = NULL;
  }
  const char *more = l->tty ? "  | " : NULL, *s = text + strspn(text, " \t");
  if (!strcmp(s, ":{")) {
    free(text);
    text = input_alloc(NULL, 1);
    *text = 0;
    char *line;
    while (input_prompt(more), (line = input_line(l)) && strcmp(line, ":}")) {
      text = input_join(text, line);
      free(line);
    }
    free(line);
  } else if (*s == ':') {
    return text;
  } else {
    if (l->last && input_resumes(l->last, text)) {
      l->last = input_add(l->last, text, input_shape(l->last).sig);
      free(text);
      text = l->last, l->last = NULL;
    }
    bool block = false; /* typed: up to a blank line */
    for (;;) {
      InputShape sh = input_shape(text);
      bool ready = input_ready(l, INPUT_WAIT_MS), typed = l->tty && !ready, need = sh.depth || sh.opens || sh.operand;
      if (typed && sh.opens) block = true;
      if (!ready && !need && !block) break;
      if (typed) input_prompt(more);
      char *line = input_line(l);
      if (!line) break;
      if (input_blank(line)) {
        l->held = line; /* not after a typed one: it only ended the input */
        if (typed) free(line), l->held = NULL;
        break;
      }
      if (!typed && !input_continues(text, line)) {
        l->held = line;
        break;
      }
      text = input_add(text, line, sh.sig);
      free(line);
    }
  }
  free(l->last);
  l->last = strdup(text);
  return text;
}

/* --------------------------------------------------------- installed files */

/* The path of rel in the installation this program runs from, PREFIX/bin/funk;
   else built, where the build has it. The result is never freed. */
static inline const char *installed(const char *rel, const char *built) {
  char exe[PATH_MAX], real[PATH_MAX];
#ifdef __APPLE__
  uint32_t n = sizeof exe;
  if (_NSGetExecutablePath(exe, &n)) return built;
#else
  ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (n < 0) return built;
  exe[n] = 0;
#endif
  if (!realpath(exe, real)) return built;
  for (int i = 0; i < 2; i++) {
    char *slash = strrchr(real, '/');
    if (!slash) return built;
    *slash = 0;
  }
  char *p = input_alloc(NULL, strlen(real) + strlen(rel) + 2);
  sprintf(p, "%s/%s", real, rel);
  if (access(p, R_OK) == 0) return p;
  free(p);
  return built;
}
#endif
