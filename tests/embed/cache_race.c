/* Sessions of one process, on their own threads, compile the same foreign
   imports into an empty cache at once, as two plugin instances may. Their
   temporary files were named by process, so one truncated another's.
   argv[1]: the .fk file; argv[2]: a directory for the caches. */
#define _DEFAULT_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

#include "libfunk.h"

enum { N = 6, ROUNDS = 3 };
static funk *fs[N];
static int ok[N];
static const char *file;
static atomic_int ready; /* macOS has no pthread_barrier_t */

static int load(funk *f, void *arg) { return funk_load_file(f, arg) ? 0 : 1; }

static void *session(void *p) {
  int i = (int)(long)p;
  atomic_fetch_add(&ready, 1);
  while (atomic_load(&ready) < N) {}
  ok[i] = funk_run(fs[i], load, (void *)file) == 0;
  return NULL;
}

int main(int argc, char **argv) {
  if (argc < 3) return 2;
  file = argv[1];
  for (int i = 0; i < N; i++)
    if (!(fs[i] = funk_new(NULL))) return 2;
  mkdir(argv[2], 0700);
  int failed = 0;
  for (int r = 0; r < ROUNDS; r++) {
    char dir[4096];
    snprintf(dir, sizeof dir, "%s/%d", argv[2], r);
    mkdir(dir, 0700);
    setenv("XDG_CACHE_HOME", dir, 1);
    atomic_store(&ready, 0);
    pthread_t t[N];
    for (int i = 0; i < N; i++) pthread_create(&t[i], NULL, session, (void *)(long)i);
    for (int i = 0; i < N; i++) pthread_join(t[i], NULL);
    for (int i = 0; i < N; i++) failed += !ok[i];
  }
  for (int i = 0; i < N; i++) funk_free(fs[i]);
  printf("failed loads: %d of %d\n", failed, N * ROUNDS);
  return failed != 0;
}
