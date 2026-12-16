/* funk_callv's typed values and funk_on_diagnostic's records (libfunk.h):
   each call's result, then each record with its place. */
#include <stdio.h>
#include <stdlib.h>

#include "libfunk.h"

static const char *const severities[] = {"error", "warning", "runtime error"};

static void diag(void *ctx, const funk_diagnostic *d) {
  (void)ctx;
  if (d->file) printf("  [%s] %s:%d:%d: %s\n", severities[d->severity], d->file, d->line, d->col, d->message);
  else printf("  [%s] %s\n", severities[d->severity], d->message);
}

static void quiet(void *ctx, int stream, const char *s, size_t n) {
  (void)ctx;
  if (stream == 1) fwrite(s, 1, n, stdout);
}

static void eval(funk *f, const char *src) {
  char *shown = NULL;
  printf("eval %s\n", src);
  funk_eval(f, src, "<test>", &shown);
  free(shown);
}

static void show(const char *what, bool ok, funk_value r) {
  printf("%s: ", what);
  if (!ok) puts("failed");
  else if (r.type == FUNK_UNIT) puts("()");
  else if (r.type == FUNK_INT) printf("Int %lld\n", (long long)r.i);
  else if (r.type == FUNK_FLOAT) printf("Float %g\n", r.f);
  else printf("Ptr %s\n", r.p ? "non-null" : "null");
}

static int run(funk *f, void *arg) {
  (void)arg;
  funk_value r;
  double buf[2] = {1.5, 2.5};
  eval(f, "scale :: Float -> Int -> Float\nscale x k = x * toFloat k");
  show("scale 1.5 3", funk_callv(f, "scale", 2, (funk_value[]){{.type = FUNK_FLOAT, .f = 1.5}, {.type = FUNK_INT, .i = 3}}, &r), r);
  eval(f, "second :: Ptr Float ->> Float\nsecond p = peek (plusPtr p 8)");
  show("second buf", funk_callv(f, "second", 1, (funk_value[]){{.type = FUNK_PTR, .p = buf}}, &r), r);
  eval(f, "same :: Ptr Float -> Ptr Float\nsame p = p");
  bool ok = funk_callv(f, "same", 1, (funk_value[]){{.type = FUNK_PTR, .p = buf}}, &r);
  printf("same buf: %s\n", ok && r.type == FUNK_PTR && r.p == buf ? "buf" : "failed");
  eval(f, "hello :: () ->> ()\nhello u = putStrLn \"hello\"");
  show("hello ()", funk_callv(f, "hello", 1, (funk_value[]){{.type = FUNK_UNIT}}, &r), r);
  long n = 41, m;
  eval(f, "inc :: Int -> Int\ninc x = x + 1");
  ok = funk_call(f, "inc", 1, &n, &m); /* before printf: its arguments' order is unspecified */
  printf("funk_call inc 41: %s %ld\n", ok ? "ok" : "failed", m);
  show("scale with an Int first", funk_callv(f, "scale", 2, (funk_value[]){{.type = FUNK_INT, .i = 1}, {.type = FUNK_INT, .i = 3}}, &r), r);
  show("scale with 3 arguments", funk_callv(f, "scale", 3, (funk_value[]){{.type = FUNK_FLOAT}, {.type = FUNK_INT}, {.type = FUNK_INT}}, &r), r);
  eval(f, "pair :: Int -> (Int, Int)\npair x = (x, x)");
  show("pair 1", funk_callv(f, "pair", 1, (funk_value[]){{.type = FUNK_INT, .i = 1}}, &r), r);
  printf("funk_call scale: %s\n", funk_call(f, "scale", 2, (long[]){1, 2}, &m) ? "ok" : "failed");
  show("nothing", funk_callv(f, "nothing", 1, (funk_value[]){{.type = FUNK_UNIT}}, &r), r);
  eval(f, "bad = 1 +");
  eval(f, "worse = True + 1");
  eval(f, "half :: Int -> Int\nhalf x = div x 0");
  show("half 4", funk_callv(f, "half", 1, (funk_value[]){{.type = FUNK_INT, .i = 4}}, &r), r);
  eval(f, "pick :: Int -> Int\npick x = case x of\n  1 -> 10");
  show("pick 2", funk_callv(f, "pick", 1, (funk_value[]){{.type = FUNK_INT, .i = 2}}, &r), r);
  funk_on_diagnostic(f, NULL, NULL);
  eval(f, "bad = 1 +");
  return 0;
}

int main(void) {
  funk *f = funk_new(NULL);
  if (!f) return 1;
  printf("api %s\n", funk_api_version() == FUNK_API_VERSION ? "matches" : "differs");
  funk_on_diagnostic(f, diag, NULL);
  funk_output(f, quiet, NULL);
  int status = funk_run(f, run, NULL);
  funk_free(f);
  return status;
}
