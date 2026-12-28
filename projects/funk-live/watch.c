/* watch.c -- see watch.h. */
#define _DEFAULT_SOURCE
#include "watch.h"

#include "input.h"

typedef struct { watch_block *a; int n; } blocks;

static char *read_all(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  char *s = input_alloc(NULL, 4097);
  size_t n = 0, got;
  while ((got = fread(s + n, 1, 4096, f)) > 0) s = input_alloc(s, (n += got) + 4097);
  fclose(f);
  s[n] = 0;
  return s;
}

static bool is_import(const char *s) { return !strncmp(s, "import", 6) && (s[6] == ' ' || s[6] == '\t'); }

static bool is_decl(const char *s) {
  InputShape sh = input_shape(s);
  return *s != ':' && !is_import(s) && (sh.decl || sh.sig);
}

/* src into blocks; *whole: it holds only definitions and imports. src is overwritten. */
static blocks split(char *src, bool *whole) {
  blocks b = {0};
  int line = 1, skipped = 0; /* blank lines and comments since the last block's last line */
  bool gap = false, verbatim = false; /* gap: a blank one; verbatim: between :{ and :} */
  *whole = true;
  for (char *s = src, *next; s; s = next, line++) {
    if ((next = strchr(s, '\n'))) *next++ = 0;
    size_t len = strlen(s);
    if (len && s[len - 1] == '\r') s[len - 1] = 0;
    watch_block *last = b.n ? &b.a[b.n - 1] : NULL;
    if (verbatim) {
      if (!strcmp(s, ":}")) verbatim = false, gap = true;
      else last->text = input_join(last->text, s);
      continue;
    }
    if (input_blank(s) || !strncmp(s + strspn(s, " \t"), "--", 2)) {
      gap |= input_blank(s);
      skipped++;
      continue;
    }
    if (last && *last->text != ':' && (!gap || *s == ' ' || *s == '\t')) {
      bool more = input_continues(last->text, s);
      if (more || (is_decl(last->text) && is_decl(s))) {
        InputShape sh = input_shape(last->text);
        for (; skipped; skipped--) last->text = input_join(last->text, ""); /* keeps line numbers */
        last->text = more ? input_add(last->text, s, sh.sig) : input_join(last->text, s);
        gap = false;
        continue;
      }
    }
    gap = false, skipped = 0;
    b.a = input_alloc(b.a, (size_t)(b.n + 1) * sizeof *b.a);
    if (!strcmp(s, ":{")) {
      verbatim = true;
      b.a[b.n++] = (watch_block){strdup(""), line, false};
    } else {
      b.a[b.n++] = (watch_block){strdup(s), line, false};
    }
  }
  for (int i = 0; i < b.n; i++)
    if (!is_import(b.a[i].text) && !is_decl(b.a[i].text)) *whole = false;
  return b;
}

/* ------------------------------------------------------- what a block uses */

typedef struct { char **a; int n; bool all; } names; /* all: a type, class, import or operator, which anything may use */

static void add_name(names *ns, const char *s, size_t n) {
  ns->a = input_alloc(ns->a, (size_t)(ns->n + 1) * sizeof *ns->a);
  ns->a[ns->n] = input_alloc(NULL, n + 1);
  memcpy(ns->a[ns->n], s, n);
  ns->a[ns->n++][n] = 0;
}

/* The names defined by text, a block of definitions: those before `=`, `|`
   and `::` at column 1, with the parameters, which do no harm. */
static void defined(names *ns, const char *text) {
  static const char *const kinds[] = {"data", "type", "newtype", "class", "instance", "infixl", "infixr", "infix", "foreign", "import", NULL};
  for (const char *s = text; s; s = strchr(s, '\n'), s = s ? s + 1 : NULL) {
    if (isspace((unsigned char)*s) || !strncmp(s, "--", 2)) continue;
    size_t n = 0;
    while (input_ident(s[n])) n++;
    if (input_in(kinds, s, n)) ns->all = true;
    for (const char *c = s; *c && *c != '\n' && *c != '=' && *c != '|';) {
      for (n = 0; input_ident(c[n]);) n++;
      if (n) add_name(ns, c, n);
      else if (c[0] == ':' && c[1] == ':') break;
      else if (*c == '`' || (input_symbol(*c) && *c != '@')) ns->all = true;
      c += n ? n : 1;
    }
  }
}

static bool uses(const char *text, const names *ns) {
  if (ns->all) return true;
  for (const char *c = text; *c;) {
    size_t n = 0;
    while (input_ident(c[n])) n++;
    for (int i = 0; n && i < ns->n; i++)
      if (strlen(ns->a[i]) == n && !memcmp(ns->a[i], c, n)) return true;
    c += n ? n : 1;
  }
  return false;
}

/* The slot a block plays: `d1`, or `p "name"`; its length, 0 if none. */
static size_t slot(const char *s) {
  size_t n = 0;
  if (*s == 'd' && isdigit((unsigned char)s[1])) {
    for (n = 1; isdigit((unsigned char)s[n]);) n++;
    return input_ident(s[n]) ? 0 : n;
  }
  if (*s != 'p' || s[1] != ' ') return 0;
  n = 1 + strspn(s + 1, " ");
  if (isdigit((unsigned char)s[n])) return n + strspn(s + n, "0123456789");
  if (s[n] != '"') return 0;
  const char *end = strchr(s + n + 1, '"');
  return end ? (size_t)(end - s) + 1 : 0;
}

static bool same_slot(const char *a, const char *b) {
  size_t n = slot(a);
  return n && n == slot(b) && !memcmp(a, b, n);
}

/* ------------------------------------------------------------------- poll */

static bool eval_block(watch *w, watch_block *b) {
  char *src = input_alloc(NULL, (size_t)b->line + strlen(b->text));
  memset(src, '\n', (size_t)b->line - 1);
  strcpy(src + b->line - 1, *b->text == ':' ? "" : b->text);
  bool ok = w->eval(*b->text == ':' ? b->text : src);
  free(src);
  w->between();
  return ok;
}

/* Does text define `pat`, which d1 plays? */
static bool defines_pat(const char *text) {
  for (const char *s = text; s; s = strchr(s, '\n'), s = s ? s + 1 : NULL)
    if (input_same_name("pat", s)) return is_decl(text);
  return false;
}

/* Slots with a block before and none now go silent; after a failed save,
   which may have misspelt one, not until a save succeeds. */
static void silence_gone(watch *w, blocks *b, bool failed) {
  for (int j = 0; j < w->n; j++) {
    const char *old = w->blocks[j].text;
    size_t n = slot(old);
    bool gone = n > 0;
    for (int i = 0; i < b->n && gone; i++) gone = !same_slot(old, b->a[i].text) && !(same_slot(old, "d1") && defines_pat(b->a[i].text));
    for (int i = 0; i < j && gone; i++) gone = !same_slot(old, w->blocks[i].text); /* once a slot */
    if (!gone) continue;
    if (failed) {
      b->a = input_alloc(b->a, (size_t)(b->n + 1) * sizeof *b->a);
      b->a[b->n++] = (watch_block){strdup(old), w->blocks[j].line, false};
      continue;
    }
    char *s = input_alloc(NULL, n + 16);
    sprintf(s, "%.*s silence", (int)n, old);
    w->eval(s);
    fprintf(stderr, "funk-live: %s\n", s);
    free(s);
  }
}

static void update(watch *w, char *src) {
  bool whole;
  blocks b = split(src, &whole);
  int ran = 0, failed = 0;
  bool changed = b.n != w->n;
  for (int i = 0; i < b.n && !changed; i++) changed = strcmp(b.a[i].text, w->blocks[i].text) || !w->blocks[i].ok;
  if (!changed) { /* comments or spacing */
  } else if (whole) {
    bool ok = w->load(w->path);
    for (int i = 0; i < b.n; i++) b.a[i].ok = ok;
    failed = !ok;
    fprintf(stderr, "funk-live: %s: %s\n", w->path, ok ? "loaded" : "not loaded; what played plays on");
  } else {
    names ns = {0};
    for (int i = 0; i < b.n; i++) { /* a block evaluated before is claimed once */
      for (int j = 0; j < w->n && !b.a[i].ok; j++)
        if (w->blocks[j].ok && !strcmp(w->blocks[j].text, b.a[i].text)) b.a[i].ok = true, w->blocks[j].ok = false;
    }
    for (int i = 0; i < b.n; i++) {
      watch_block *k = &b.a[i];
      if (k->ok && !uses(k->text, &ns)) continue;
      ran++;
      if (!(k->ok = eval_block(w, k))) failed++;
      else if (is_decl(k->text) || is_import(k->text)) defined(&ns, k->text);
    }
    for (int i = 0; i < ns.n; i++) free(ns.a[i]);
    free(ns.a);
    if (failed) fprintf(stderr, "funk-live: %s: %d of %d changed blocks failed; what they would replace plays on\n", w->path, failed, ran);
    else fprintf(stderr, "funk-live: %s: %d of %d blocks evaluated\n", w->path, ran, b.n);
  }
  silence_gone(w, &b, failed);
  for (int j = 0; j < w->n; j++) free(w->blocks[j].text);
  free(w->blocks);
  w->blocks = b.a;
  w->n = b.n;
}

static bool same_file(const struct stat *a, const struct stat *b) {
#ifdef __APPLE__
  bool t = a->st_mtimespec.tv_sec == b->st_mtimespec.tv_sec && a->st_mtimespec.tv_nsec == b->st_mtimespec.tv_nsec;
#else
  bool t = a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec;
#endif
  return t && a->st_ino == b->st_ino && a->st_size == b->st_size;
}

void watch_poll(watch *w) {
  struct stat st;
  if (stat(w->path, &st)) { /* an editor may replace the file: it is back at a later poll */
    if (!w->missing && !w->seen) fprintf(stderr, "funk-live: %s: waiting for the file\n", w->path);
    w->missing = true;
    return;
  }
  w->missing = false;
  bool same = w->seen && same_file(&st, &w->st);
  w->st = st;
  w->seen = true;
  if (!same) w->settling = true; /* read at the next poll, unless it is still being written */
  if (!same || !w->settling) return;
  w->settling = false;
  char *src = read_all(w->path);
  if (src) update(w, src);
  free(src);
}
