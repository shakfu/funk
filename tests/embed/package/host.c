/* host.c -- libfunk.h through the installed package: the api version,
   the installed modules, a typed call and errors as records. */
#include <stdio.h>
#include <stdlib.h>

#include "libfunk.h"

static void diagnostic(void *ctx, const funk_diagnostic *d) {
  (void)ctx;
  printf("diagnostic %d %s:%d:%d %s\n", d->severity, d->file ? d->file : "-", d->line, d->col, d->message);
}

static void output(void *ctx, int stream, const char *s, size_t n) {
  (void)ctx;
  if (stream == 1) fwrite(s, 1, n, stdout); /* messages arrive as records */
}

static int body(funk *f, void *arg) {
  (void)arg;
  funk_module_dir(f, FUNK_MODULE_DIR);
  char *shown = NULL;
  if (!funk_eval(f, "sum [1..10]", "<host>", &shown)) return 1;
  puts(shown);
  free(shown);
  if (!funk_eval(f, "import pattern as p", "<host>", &shown)) return 1;
  if (!funk_eval(f, "perCycle :: Float -> Int\nperCycle k = length (p.onsets (p.fast (p.pure k) (p.atom 1)) (p.Span 0 p.cycleTicks))",
                 "<host>", &shown))
    return 1;
  funk_value r;
  if (!funk_callv(f, "perCycle", 1, (funk_value[]){{.type = FUNK_FLOAT, .f = 4}}, &r) || r.type != FUNK_INT) return 1;
  printf("onsets %lld\n", (long long)r.i);
  if (funk_eval(f, "x = p.nosuch", "<host>", &shown)) return 1;
  return 0;
}

int main(void) {
  if (funk_api_version() != FUNK_API_VERSION) {
    fprintf(stderr, "libfunk's api is version %d; this host was built for %d\n", funk_api_version(), FUNK_API_VERSION);
    return 1;
  }
  funk *f = funk_new(NULL);
  if (!f) return 1;
  funk_on_diagnostic(f, diagnostic, NULL);
  funk_output(f, output, NULL);
  int status = funk_run(f, body, NULL);
  funk_free(f);
  return status;
}
