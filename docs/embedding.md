# Embedding funk

A host program runs funk code through `libfunk`, a static C library. Its api is [libfunk.h](../projects/funk/src/libfunk.h). This guide covers the stable part of it. [tests/embed/package](../tests/embed/package) is the example host. The test `embed/package` builds that host against an installed funk and runs it.

The design record is [docs/dev/embedding.md](dev/embedding.md).

## Install and link

```sh
cmake -B build && cmake --build build
cmake --install build --prefix DIR
```

This installs two CMake packages into `DIR`:

| Package | Target | Variables | Contents |
|-|-|-|-|
| `funk` | `funk::libfunk` | `FUNK_MODULE_DIR` | `libfunk.a`, `libfunk.h`, the `funk` command, `lib/*.fk` in `share/funk/lib` |
| `funkgraph` | `funkgraph::funkgraph` | `FUNKGRAPH_INCLUDE_DIR`, `FUNKGRAPH_DSP_LIB` | the audio graph player, its headers in `include/funkgraph`, `lib/kernels.fk` compiled to `lib/funk/funkdsp.so` |

`funkgraph` needs nothing of libfunk. A host that renders audio without funk code can use it alone.

```cmake
set(CMAKE_C_STANDARD 11)  # libfunk.h has an anonymous union
find_package(funk 0.13.0 EXACT REQUIRED)
add_executable(host host.c)
target_link_libraries(host PRIVATE funk::libfunk)
target_compile_definitions(host PRIVATE FUNK_MODULE_DIR="${FUNK_MODULE_DIR}")
```

Both packages require the exact release they were built from.

## Stability

The functions above the "Tools" line in `libfunk.h` are stable. Within one `FUNK_API_VERSION` they keep these:

- their signatures;
- their structs' layouts;
- their documented behaviour.

New functions may be added. Any change to a stable function bumps `FUNK_API_VERSION`. The functions under "Tools" serve the `funk` command and may change in any release.

Check the version at start-up. A host can be built with one header and linked with another library:

```c
if (funk_api_version() != FUNK_API_VERSION) return 1;
```

The `lib/*.fk` modules have no stability promise yet. `pattern` has an export list that hides its helpers. Its other names are those of Tidal, or names the hosts use.

## Sessions and threads

`funk_new` starts a session. A session has its own heap, compiler and thread. The thread runs on the large stack the runtime needs. Up to 256 sessions can run at once.

Most functions must run on the session's thread. `funk_run(f, fn, arg)` runs `fn` there and returns its result. These functions may be called from any thread:

- `funk_free`
- `funk_interrupt`
- `funk_output`
- `funk_on_diagnostic`
- `funk_on_fatal`

```c
static int body(funk *f, void *arg) {
  char *shown;
  funk_module_dir(f, FUNK_MODULE_DIR);
  if (!funk_eval(f, "sum [1..10]", "<host>", &shown)) return 1;
  puts(shown);  /* 55 */
  free(shown);
  return 0;
}

funk *f = funk_new(NULL);
int status = funk_run(f, body, NULL);
funk_free(f);
```

No function exits the process on an error. Each one reports the error and returns `false` or `NULL`.

## Evaluating and calling

These functions compile code:

- `funk_eval` evaluates one input, a declaration or an expression, as at the REPL. A later definition of a name replaces the earlier one.
- `funk_load_file` loads a file, as the REPL's `:l` does.
- `funk_defined(f, name)` reports whether the last input bound `name`.

`funk_callv` calls a global function without compiling. A host can call it at a fixed rate, such as once per audio window. It takes 1 to 8 arguments, each a `funk_value`:

| `funk_type` | funk type | field |
|-|-|-|
| `FUNK_UNIT` | `()` | none |
| `FUNK_INT` | `Int` | `i` |
| `FUNK_FLOAT` | `Float` | `f` |
| `FUNK_PTR` | `Ptr a`, any `a` | `p` |

The result has the same four types. A function of no arguments takes `()`, as in `hush :: () ->> ()`.

```c
funk_eval(f, "scale :: Float -> Int -> Float\nscale x k = x * toFloat k", "<host>", &shown);
funk_value r;
funk_callv(f, "scale", 2, (funk_value[]){{.type = FUNK_FLOAT, .f = 1.5}, {.type = FUNK_INT, .i = 3}}, &r);
/* r.type == FUNK_FLOAT, r.f == 4.5 */
```

The call fails if an argument's type differs from the parameter's type. It also fails if the result is another type, such as a tuple. To pass a buffer, pass a `Ptr` and read it with `peek`. `funk_call` is the older form, for `Int` arguments only.

`funk_callv` is the one call a C function may make while funk code is calling that function.

## Errors

By default, messages go to stderr as text. `funk_output` redirects them to a callback as stream 2. Program output arrives as stream 1.

`funk_on_diagnostic` delivers each error and warning as a record:

```c
static void diagnostic(void *ctx, const funk_diagnostic *d) {
  /* d->severity: FUNK_ERROR, FUNK_WARNING or FUNK_RUNTIME_ERROR
     d->file, d->line, d->col: NULL and 0 when the message has no place
     d->message: without the "file:1:2: error: " prefix */
}
funk_on_diagnostic(f, diagnostic, NULL);
```

Set the callback before the session's first job, or inside one. The record arrives before the text, on the session's thread. Its strings last only for the callback, which must not call funk. Compile errors and warnings have a place. A non-exhaustive `case` that fails at run time also has one; other runtime errors do not. Two kinds of message arrive as text only:

- messages about a misused api, such as a call from the wrong thread;
- `trace` output.

## C from funk

A foreign import calls a C function or reads a C variable. A plugin does not export its symbols, so it has two ways to supply them:

- `funk_provide(f, "name", addr)` supplies one address.
- `funk_glue` takes the import's glue, generated with `funk emit-c --glue` and linked into the host. With glue, the host needs no C compiler at run time.

Without either, the interpreter compiles the glue with `$CC` and caches it. `funk_config.cc_args` passes `-I`, `-L` and `-l` to that compiler. For `lib/graph.fk`'s imports, pass `-I` with `FUNKGRAPH_INCLUDE_DIR`. [docs/dev/ffi.md](dev/ffi.md) covers foreign imports.

## Audio

`funk_compile_kernels` compiles a file's `foreign export`s into a library for `dlopen`. funkgraph runs those kernels on the audio thread, and `FUNKGRAPH_DSP_LIB` holds the built-in ones. See [docs/dev/audio.md](dev/audio.md) and `graph.h`.
