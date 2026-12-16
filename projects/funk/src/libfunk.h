/* libfunk.h -- the library's api, for hosts that embed funk and for the
   funk command (cli/main.c). It includes nothing of the compiler's own
   headers, so a host sees only these functions. docs/embedding.md is the
   guide.

   Stability: the functions above "Tools" are the stable api. Within one
   FUNK_API_VERSION they keep their signatures, their structs' layouts and
   their documented behaviour; new functions may be added. A change to any
   of them bumps FUNK_API_VERSION. The functions under "Tools" serve the
   funk command and may change in any release.

   A session, funk, owns a thread on the large stack the runtime needs;
   funk_run runs a host's function there. The other functions taking a
   funk run on that thread, inside funk_run, but for funk_free,
   funk_interrupt, funk_output, funk_on_diagnostic and funk_on_fatal.
   Sessions share nothing but the process: each has its own heap, compiler
   and thread, up to 256 at once (docs/dev/embedding.md, phase 2). Errors
   are reported as messages (funk_output, funk_on_diagnostic); functions
   return false (or NULL) after one, and never exit. */
#ifndef LIBFUNK_H
#define LIBFUNK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(default) /* libfunk hides everything else */

/* The release, such as "0.13.0". */
const char *funk_version(void);

/* The stable api's version: a host compares funk_api_version() with
   FUNK_API_VERSION, the version of the header it was built with. */
#define FUNK_API_VERSION 1
int funk_api_version(void);

typedef struct funk funk;

/* heap: the heap's limit, beyond which allocation is the runtime error
   "out of memory" after a full collection; threshold: the least allocation
   from one collection's end to the next's, which is twice the live data if
   that is more, kept at most a quarter of the limit;
   stack: beyond which recursion is the runtime error "stack overflow". In
   bytes; 0 keeps a default: 64 GiB of address space, 128 MiB, 4 GiB. The
   heap is at least 4 MiB, the stack 32 MiB. cc_args (-I, -l, -L) are for
   foreign-import glue and funk_build; the strings must outlive the session.
   An overflow in C called from funk abandons its frames: locks it holds stay
   held, and C++ destructors do not run. */
typedef struct {
  size_t heap, threshold, stack;
  const char *const *cc_args;
  int ncc_args;
} funk_config;

/* A session: starts its thread and compiles the prelude there. c may be
   NULL, for the defaults. NULL on error. */
funk *funk_new(const funk_config *c);

/* Run fn(f, arg) on f's thread and return what it returns. From another
   thread, it waits for the job before it, then for fn. */
int funk_run(funk *f, int (*fn)(funk *f, void *arg), void *arg);

/* Stops f's thread, after its job; not from that thread. The replaced
   signal handlers are installed again. */
void funk_free(funk *f);

/* fn runs on an error funk cannot recover from in f's thread, such as
   malloc failing or a stack overflow inside a system library; then the
   process exits. It may save the host's work; it must not call funk.
   After a stack overflow it runs in a signal handler, on a 1 MiB stack,
   and malloc may be locked; 5 seconds later SIGALRM ends the process,
   unless the host handles SIGALRM. */
void funk_on_fatal(funk *f, void (*fn)(void *ctx, const char *msg), void *ctx);

/* Search dir for imported modules, after the importing file's own
   directory; in the order given (modules.md). The string must outlive
   the session. */
void funk_module_dir(funk *f, const char *dir);

/* Foreign imports of the C name `name`, a function or variable, use addr
   rather than a symbol of the process, which a plugin does not export.
   The import's header still declares it. Before the code that imports it
   loads; the string must outlive the session. False if name is not a C
   identifier or addr is NULL. */
bool funk_provide(funk *f, const char *name, void *addr);

/* Glue linked into the host, from `funk emit-c --glue`: a foreign import
   whose key is in glue[0..n) uses the wrapper given there, and needs no C
   compiler. An import without a matching key, or whose type, C name or
   header has changed since, is compiled as before. Before the code that
   imports it loads. */
typedef struct {
  uint64_t key;
  void *code;
} funk_glue_entry;
void funk_glue(funk *f, const funk_glue_entry *glue, int n);

/* path's foreign exports compiled by $CC into a library for dlopen, cached by
   source: its path, malloc'd, or NULL on error, with the compiler's messages in
   funk_output. Each session compiles one file: exports cannot be installed, so a
   host uses a new session for each, not the one it evaluates in. */
char *funk_compile_kernels(funk *f, const char *path);

/* Load path into the session, as the REPL's :l does. */
bool funk_load_file(funk *f, const char *path);

/* Evaluate src, a declaration or an expression, as REPL input named name
   in messages. *shown is the expression's value shown, or NULL for a
   declaration or `()`; the caller frees it. */
bool funk_eval(funk *f, const char *src, const char *name, char **shown);

/* True if the last funk_eval or funk_load_file succeeded and bound the
   top-level name, as `sig = ...` binds sig; false after an expression. */
bool funk_defined(funk *f, const char *name);

/* From any thread: f's running funk_run_file, funk_load_file, funk_eval or
   funk_call or funk_callv stops with the runtime error "interrupted". Interpreted code
   checks at each call, so a loop stops; a long primitive, such as sorting,
   finishes first, and waitEvent wakes for it. A call that starts afterwards
   clears it. */
void funk_interrupt(funk *f);

/* Send what funk writes to out instead of stdout and stderr: stream 1 is
   the program's output (putStr, print), 2 its messages (compile and runtime
   errors, warnings, trace), one call per message. NULL restores them.
   Output of the C compiler that builds foreign-import glue is not included. */
void funk_output(funk *f, void (*out)(void *ctx, int stream, const char *s, size_t n), void *ctx);

/* A value funk_callv passes or returns: (), Int, Float or a Ptr of any
   type, which funk reads as the C address p. */
typedef enum { FUNK_UNIT, FUNK_INT, FUNK_FLOAT, FUNK_PTR } funk_type;
typedef struct {
  funk_type type;
  union {
    int64_t i;
    double f;
    void *p;
  };
} funk_value;

/* A message as a record. file is NULL, and line and col 0, when it has no
   place in the source; line and col count from 1. message has no prefix
   (`path:1:2: error: `, `runtime error: `) and no newline. FUNK_ERROR is
   a compile error or one of libfunk's own, such as an unknown name given to
   funk_callv; FUNK_RUNTIME_ERROR, an error while funk code runs. */
typedef enum { FUNK_ERROR, FUNK_WARNING, FUNK_RUNTIME_ERROR } funk_severity;
typedef struct {
  funk_severity severity;
  const char *file;
  int line, col;
  const char *message;
} funk_diagnostic;

/* fn gets each error and warning of f's as a record, on f's thread, before
   its text goes to funk_output's stream 2; d and its strings last only for
   the call, and fn must not call funk. Messages about a misused api, such
   as a call from the wrong thread, and trace output are text alone. NULL
   removes it. Set it before the session's first job, or from inside one. */
void funk_on_diagnostic(funk *f, void (*fn)(void *ctx, const funk_diagnostic *d), void *ctx);

/* Call the global name, the newest definition of it, with n arguments
   (1 to 8); args[i].type must be the type of its parameter i, with `->` or
   `->>` arrows, and the result after n arguments must be (), Int, Float or
   a Ptr. *result gets it, with its type. A function of no arguments takes
   (), as `hush :: () ->> ()`. Unlike funk_eval, it compiles nothing, so a
   host may call it at a fixed rate for as long as it runs. It is the one
   call a function given to funk_provide may make while funk code calls
   it; the calls that compile fail there. */
bool funk_callv(funk *f, const char *name, int n, const funk_value *args, funk_value *result);

/* funk_callv for a function of type Int -> ... -> Int. */
bool funk_call(funk *f, const char *name, int n, const long *args, long *result);

/* The type of the expression src, named name in messages; the caller
   frees it. NULL on error. */
char *funk_type_of(funk *f, const char *src, const char *name);

/* ---------------------------------------------------------------- Tools
   The funk command's backends: no stability promise between releases. */

/* Parse and type-check path, running nothing; it need not define `main`. */
bool funk_check_file(funk *f, const char *path);

/* Interpret path and run its `main`. */
bool funk_run_file(funk *f, const char *path);

/* The C program for path, which must define `main`; NULL on error. */
char *funk_emit_c(funk *f, const char *path);

/* Which optimizations applied to path's functions, as funk_emit_c compiles
   it: a line per pipeline fused or refused, and per function's worker, with
   its parameters' and result's representations, by line; NULL on error. */
char *funk_opt_report(funk *f, const char *path);

/* path's foreign exports alone, as C without the runtime, for a host to
   load (docs/dev/audio.md, D); path need not define `main`. NULL on error. */
char *funk_emit_kernels(funk *f, const char *path);

/* The glue of the foreign imports of path and what it imports, as C to link
   with libfunk, defining funk_glue_table and funk_glue_count for funk_glue;
   path need not define `main`. NULL on an error, reported. */
char *funk_emit_glue(funk *f, const char *path);

/* Compile path to the executable exe with $CC at C optimization level opt
   ("0" to "3", "s", "z"); the compiler's exit status, or -1 before it runs. */
int funk_build(funk *f, const char *path, const char *exe, const char *opt);

#pragma GCC visibility pop

#endif
