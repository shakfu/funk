/* A host function that funk code calls may call funk_call on the same
   session. Its runtime jump is restored after it, so a later error in the
   outer evaluation returns from funk_eval: the host goes on. A compile
   from such a function is refused. argv[1]: the directory of nested.h. */
#include <stdio.h>
#include <stdlib.h>

#include "libfunk.h"
#include "nested.h"

static funk *F;

long nested_cb(long x) {
  long r = 0;
  if (!funk_call(F, "g", 1, &x, &r)) puts("nested funk_call failed");
  return r;
}

long nested_eval(long x) {
  char *shown = NULL;
  bool ok = funk_eval(F, "1 + 1", "<nested>", &shown);
  printf("nested funk_eval: %s\n", ok ? "ran" : "refused");
  free(shown);
  return x;
}

static void eval(funk *f, const char *src) {
  char *shown = NULL;
  bool ok = funk_eval(f, src, "<test>", &shown);
  printf("%s %s\n", ok ? "ok  " : "fail", shown ? shown : "-");
  free(shown);
}

static int run(funk *f, void *arg) {
  (void)arg;
  funk_provide(f, "nested_cb", (void *)nested_cb);
  funk_provide(f, "nested_eval", (void *)nested_eval);
  eval(f, "foreign import ccall \"nested.h nested_cb\" cb :: CLong ->> CLong");
  eval(f, "foreign import ccall \"nested.h nested_eval\" ev :: CLong ->> CLong");
  eval(f, "g :: Int -> Int\ng x = x + 1");
  eval(f, "primFromCLong (cb (primToCLong 1))");
  eval(f, "primFromCLong (cb (primToCLong 1)) + div 1 0"); /* fails after the nested call returned */
  eval(f, "primFromCLong (ev (primToCLong 7))");
  eval(f, "2 + 2");
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 2) return 2;
  const char *inc = NULL;
  char buf[4096];
  snprintf(buf, sizeof buf, "-I%s", argv[1]);
  inc = buf;
  F = funk_new(&(funk_config){.cc_args = &inc, .ncc_args = 1});
  if (!F) return 1;
  int status = funk_run(F, run, NULL);
  funk_free(F);
  printf("host continues, status %d\n", status);
  return status;
}
