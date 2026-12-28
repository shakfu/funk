/* watch.h -- funk-live --watch FILE: play FILE, and what changes in it at each save.

   FILE is a list of blocks: an input (input.h), or adjacent lines of
   definitions, so that a function's clauses stay together. A save evaluates
   the blocks that are new, and those after them that use a name a new
   definition gives. A slot whose block is gone goes silent. A block that
   fails is reported and tried again at the next save; what it would have
   replaced plays on. A file of definitions alone is a module, whose order
   is free, so it is loaded whole. */
#ifndef FUNK_WATCH_H
#define FUNK_WATCH_H
#include <stdbool.h>
#include <sys/stat.h>

typedef struct {
  char *text;
  int line;
  bool ok; /* evaluated without an error */
} watch_block;

typedef struct {
  const char *path;
  bool (*eval)(const char *src);  /* one block, with newlines before it so that its errors have FILE's lines */
  bool (*load)(const char *path);
  void (*between)(void);          /* after each block: events due are sent */
  watch_block *blocks;
  int n;
  struct stat st;
  bool seen, settling, missing;
} watch;

/* If FILE has been saved since the last call, evaluate the changes. Cheap when it has not. */
void watch_poll(watch *w);
#endif
