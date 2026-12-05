# Embedding: multi-instance scope

Status: scope, 2026-10-27, of funk 0.6.0; phase 2 designed 2026-10-30. Hosts: Max, Pure Data, VST3/AU/CLAP plugins, Eurorack, [psnd](https://github.com/shakfu/psnd) ([261027-lang-review.md](261027-lang-review.md#addendum-target-users-and-hosts)). It asks what a host needs to run several funk programs in one process.

funk-live was named funk-midi until 2026-11-23.

**Recommendation**, revised 2026-10-30. Phase 0 is done. Do phase 2 next: a session per instance, its state passed as an explicit pointer ([261030-session-measurements.md](261030-session-measurements.md)). Defer phase 1, namespaces in one runtime, to hosts with hundreds of small instances. Phase 1 was first because phase 2 seemed to slow compiled code; compiled programs keep a static struct, so it does not. Phase 1 also shares one heap limit and one collector across instances, and its main unknown, an undo log per instance, is still open.

## What is global today

Writable file-scope symbols, counted with `nm` on `build/projects/funk/CMakeFiles/libfunk.dir/src/*.o`. A vector appears as three symbols, so counts are approximate.

| Layer | Files | Writable globals | Holds |
|-|-|-|-|
| Runtime | `rt.c` | ~75 | heap and chunks, free lists, bump pointers, GC cycle state, stack snapshot, stables, export ring, constructor table, GC stats |
| Compiler | `check.c` ~55, `elab.c` ~23, `driver.c` ~18, `fuse.c` ~16, `cgen.c` ~7, `util.c` ~7, `interp.c`, `resolve.c`, `parse.c` ~4 each | ~140 | type and class maps, inference counters, prelude, loaded modules, intern table, undo log, interpreter global values |

Process-wide resources outside those globals:

- `task_main` installs `SIGSEGV` and `SIGBUS` handlers (`projects/funk/src/rt.c`), used by the stack snapshot's write barrier and the stack guard.

- `fk_run` reserves a 4 GiB stack and starts its own thread. `heap_reserve` claims 64 GiB of address space; `gc_min` is 128 MiB.

- 17 calls to `exit()`: 13 in `rt.c`, 4 in `util.c`. Stack overflow calls `_exit(1)` where it cannot unwind (phase 0, item 2).

- `funk_build` writes executables only. `-shared` is used only for foreign-import glue (`projects/funk/src/ffi.c`).

Real-time exports already support many instances: they do not touch the heap, and state arrives through a `Ptr` argument ([realtime.md](realtime.md), R4). The blocked part is funk's own thread: patterns, reload, control.

## Phase 0: embedding basics

Needed by every host, whatever follows.

1. **Chain signal handlers.** Done, 2026-10-28: `pass_on` in `rt.c`; test `embed/signals`. A host's handler installed before funk's gets the faults that are not funk's; one installed after funk's must pass funk's on, or the stack snapshot's write barrier breaks. When `funk_main` returns, the replaced handlers are installed again.

2. **Never end the host process.** Partly done, 2026-10-28: a full heap is the runtime error "out of memory", after a full collection, so a host recovers (test `embed/memory`). Two exits stay, by decision:
   - **`malloc` returning NULL**, in the compiler, the runtime's tables and the collector's mark stack and stack copy. It runs `funk_on_fatal`'s hook, then exits. On macOS, and on Linux with its default overcommit, `malloc` of these sizes does not fail: the system swaps or kills the process first (from the platforms' documented behaviour, not measured). Making the collector's buffers unable to fail means reserving them up front, the mark stack as large as the heap's limit; not worth it for a failure that does not occur.

   - **Stack overflow where unwinding is unsafe.** Done otherwise, 2026-11-01: an overflow in C called from a session, a foreign import or a host's function, is the runtime error "stack overflow" (test `embed/overflow`). The fault's handler returns to a function on the session's stack, over `siglongjmp`, which would leave the signal mask and signal stack to restore on each platform. It exits, after `funk_on_fatal`'s hook, when the fault is in a system library, by the path of its image, since one may hold a lock; in the allocator or collector; or when no error target lies above the room the message needs. An image that defines `malloc` counts as a system library, for hosts that link their own allocator. Accepted, as the alternative is exiting every time:
     - A non-system C library's own lock stays held, and its C++ destructors do not run.

     - Only the top frame is checked, so a system function that holds a lock and calls back into C, as `dl_iterate_phdr` does, is not seen. Walking frames needs frame pointers, which Linux x86-64 builds often omit, and a runaway recursion has millions.

     - The handler's `dladdr` is not async-signal-safe.

     The hook runs on the handler's 1 MiB stack, and may wait on a lock the overflow left held, so `alarm(5)` bounds it. Compiled programs have no host, and still exit.

3. **Output and error callbacks.** Done, 2026-10-28: `funk_output` in `libfunk.h`; test `embed/output`. The C compiler's output for foreign-import glue still goes to stderr.

4. **Memory sizes.** Done, 2026-10-28: `funk_memory(heap, threshold, stack)` before `funk_main`; test `embed/memory`. The threshold stays at most a quarter of the heap's limit. Empty chunks are reusable by any size class; those beyond the threshold go back to the system, and after "out of memory" a full collection runs at once, so the heap falls back. In the CLAP plugin, a 512 MiB limit reached left the host at 217 MiB, against 589 MiB before.

5. **Symbol isolation.** Done, 2026-10-29, but for `funk build --shared`:
   - `libfunk` is built with `-fvisibility=hidden` and exports only `libfunk.h`'s `funk_*` (test `embed/exports`). `cmake --install` installs `libfunk.a`, `libfunk.h` and a CMake package, `find_package(funk)` giving `funk::libfunk` (test `embed/package`).

   - Foreign-import glue reaches the runtime through pointers that `ffi_load` sets after loading it, not through symbols (`GLUE_NAMES` in `ffi.c`; test `embed/plugin`). Measured on macOS before the change, with two modules each embedding `libfunk`: loaded `RTLD_LOCAL`, or exporting only an entry point as a CLAP plugin does, glue failed to load (`symbol not found in flat namespace`); loaded `RTLD_GLOBAL`, the second module's glue bound the first's runtime. The glue's cache key includes the path of the image that loads it, since two plugins loading one file would share one image and one set of pointers.

   - A host's own functions and variables reach imports the same way, through `funk_provide` (test `embed/plugin`, with a `static` function). `funk-live` provides `funkgraph`'s functions to `lib/graph.fk`'s imports, and no longer exports its symbols.

   - **`funk build --shared`**, a library with its own private runtime. Deferred: `funk emit-c --kernels` covers a compiled synth inside an interpreting host ([audio.md](audio.md), D) without a second runtime. A full runtime per library needs an entry point that starts its thread, 64 GiB of address space and a 4 GiB stack each, and an overflow's recovery extended to compiled programs (item 2).

6. **Interrupts.** Done, 2026-10-28: `funk_interrupt`; test `embed/interrupt`. Needed for a host's Stop; not in the first list. Since 2026-12-05 it also wakes a `waitEvent` that waits for an event, so `funk_free` cannot hang on one.

   A function given to `funk_provide` may call `funk_call` while funk code calls it; the calls that compile fail there with a message (test `embed/nested`). A nested `funk_call`'s error returns to its own caller, not past the outer one's frames.

## Phase 1: instances in one runtime

Deferred, 2026-10-30, behind phase 2; see the recommendation.

One runtime per process: one heap, one funk thread, one compiler. An instance is a namespace in it. Pd runs all objects on one thread; Max's calls can be queued onto funk's thread; real-time exports stay off it.

1. **Instance = module prefix.** `qualify.c` already prefixes a module's names. Add `funk_instance_new` and `funk_instance_free`; freeing drops the instance's global values and stables for the collector.

2. **Reload = redefine within an instance.** Check whether the undo log (`undo_mark`, `undo_to`) can roll back one instance's definitions alone.

3. **Queue host calls onto funk's thread.** The ring carries exports to funk's thread; hosts need the reverse direction, with results by callback. Today `fk_ffi_enter` aborts off funk's thread. `funk_call` (2026-10-28, [patterns.md](patterns.md)) is the synchronous form, for a host already on funk's thread; the queue would carry its calls.

4. **Serialize compiles with a mutex.** The compiler's globals then stay.

Acceptance test: a Pd external with two instances running different code, one reloaded while the other plays.

## Phase 2: sessions

A `funk *` on every call; nothing mutable shared between sessions but a process registry.

### API

```c
typedef struct funk funk;
typedef struct {
  size_t heap, threshold, stack; /* 0 keeps a default */
  const char *const *cc_args; int ncc_args;
} funk_config;

funk *funk_new(const funk_config *c); /* starts the session's thread, compiles the prelude */
void funk_free(funk *f);
int funk_run(funk *f, int (*fn)(funk *, void *), void *arg); /* fn on f's thread */
/* any thread: funk_interrupt, funk_output, funk_on_fatal; the rest, as
   before with f first, inside funk_run */
```

`funk_new` and `funk_run` replace `funk_main` and `funk_init`; `funk_config`, `funk_memory`. `funk_output` and `funk_on_fatal` stay setters, since hosts change them while a session runs (`embed/output`, `embed/memory`).

### Threads

Each session owns a thread, on the runtime's large stack; a host thread has 512 KB to 8 MB, and the collector and stack-overflow check need the guarded one. `funk_run` from another thread queues its job and waits; from `f`'s thread it runs at once (phase 1's item 3). Any other call off `f`'s thread fails with a message rather than queueing, so a host sees each crossing. A session is never on two threads at once, so it takes no locks. Over the host entering a session on its own thread: that needs a stack switch per entry, which is what `funk_main` did.

### State

| Kind | Examples | Where |
|-|-|-|
| Fixed for the process | `fk_prims`, `page_size`, the builtin nullaries | global, `const` or set once |
| Runtime | heap, free lists, bump pointers, collector, stables, export ring, `fk_cons`, stack guard, `fk_error_jmp`, interrupt flag, callbacks | `FkRt`, in `funk` |
| Compiler | `check.c`'s tables, `elab.c`, `driver.c`'s modules and prelude, the undo log, `gvals`, `ffi.c`'s provided names and linked glue | `FkCompiler`, a part per file, in `funk` |
| Function-local scratch | `fk_p_getline`'s buffer, `verify_marks` | moved into the structs |
| Process-wide by nature | `SIGSEGV`/`SIGBUS` handlers, the live sessions | the registry |

- `fk_true`, `fk_false`, `fk_unit` and `fk_nil` point to static objects, never collected, as compiled programs already have them (`fk_nullaries`); the variables hold the same address in every session.

- The registry installs the signal handler with the first session and removes it with the last. The handler finds the faulting session by address, its snapshot and stack guard, and passes other faults on. Each session saving and restoring the previous handler breaks when sessions end out of order.

### Reaching the state: the stack

Decided 2026-10-30, over an explicit pointer. Each session's stack lies in an 8 GiB slot of address space aligned to 8 GiB, and the slot's last word, in a page above the stack, points to the session's `FkRt`. Code on the session's thread finds it in three instructions: read `sp`, set its low bits, load (`fk_here` in `rt.h`). Go keeps its current goroutine in a register for the same reason. Measured against today's build: 0.996, as free as a pointer by load (0.999); a thread-local pointer costs the interpreter 27% ([261030-session-measurements.md](261030-session-measurements.md)).

An explicit pointer, as Lua passes `lua_State *`, measured as free, but every runtime function, primitive and glue wrapper, the interpreter and compiled code's calls would take it. The slot changes no signature. Its risk: code on a session's thread running on another stack, such as a C library that switches stacks and calls back into funk, reads a wrong pointer; a callback trampoline can check that `sp` is inside its session's slot.

The page above the stack is not the thread's: glibc keeps a thread's own data at the top of the stack it is given.

Code off a session's thread does not use the slot:

- the API's calls from a host's thread use `f`'s session;

- `fk_on_funk_thread`, output and `fk_ffi_enter` in glue use a thread-local set on the session's thread, `NULL` elsewhere; none is on a hot path;

- the signal handler, which runs on its own stack, and the queued-callback ring, claimed on any thread, use the session started last until the registry (step 6) finds it by address and by stable pointer.

Compiled programs are one session: the runtime pasted into them is built without `FK_SESSIONS`, and keeps a static `FkRt`, separate allocator statics and `rt.h`'s variables as globals, so they cost what they did.

### Glue

`ffi_load` wrote the runtime's addresses into each glue `.so` (`GLUE_NAMES`). Two sessions loading one cached `.so` share its image, so the second's addresses would replace the first's. The functions stay process-wide and `fk_true` and its kin are static objects; `fk_cb_failed`, `fk_callback_depth`, `fk_snap_lo` and `fk_error_jmp` are reached through the slot, as glue is compiled with `FK_SESSIONS`. One image then serves every session.

### Steps

Each passes `make test`.

1. Measure. Done, 2026-10-30.

2. The API alone: `funk *` in `libfunk.h`, backed by the one global session; the CLI, `funk-live`, the plugin and `embed/*` move to it. Done, 2026-10-30, with the session's thread (from step 6); test `embed/session`. A process makes one session in its life until step 4.

3. Static builtin nullaries; `const` on fixed tables. Done, 2026-10-30: `False`, `True`, `()` and `[]` are one read-only object each in `libfunk` (`builtin_nullaries`); before, `fk_init` `calloc`ed them, so with `fk_cons` per session, each session would have made its own `True`, and the interpreter compares by address. Few tables were left to make `const`: the initialized globals are mostly `funk_config`'s sizes, which move into `FkRt`.

4. `FkRt` and the session argument in the runtime and interpreter; glue binding. Benchmarks against step 3. In two parts:
   - 4a, done 2026-10-30: 73 of `rt.c`'s file-scope statics are fields of one static `FkRt`, reached as `RT->x` with `RT` a constant address; no signature changed. The compiler found each use, with the declarations removed, so a local of the same name was left alone; `#ifdef` branches it did not compile were checked by hand (one, Linux's `sem_init`). The export ring is `calloc`ed: in a struct with an initializer, its 512 KiB became initialized data, and a compiled `lists` grew from 114 to 693 KB. `alloc`'s five fields stay separate statics: in any struct, compiled `lists` ran 15% slower ([measurements](261030-session-measurements.md#the-allocators-fields)). Against HEAD: compiled +0.1%, interpreted +0.2% (geometric means). `rt.c`'s writable symbols: 107 to 40.

   - 4b, done 2026-10-30: the session found from the stack ([above](#reaching-the-state-the-stack)), in `libfunk` (`FK_SESSIONS`); `fk_start` allocates each session's `FkRt` and its stack's slot, and `fk_init` runs on the session's thread. `rt.h`'s variables (`fk_marking`, `fk_cb_failed`, `fk_snap_lo`, `fk_error_jmp`, `fk_cons` and their kin) head `FkRt` as `FkShared`; `alloc`'s fields are the session's. Compiled programs are unchanged. Glue no longer takes the four variables' addresses. A failed `funk_new`'s message goes to stderr: output callbacks are a session's. Against HEAD: interpreted +0.1%, compiled -0.0% to +0.6% (geometric means); compiled output had looked up its session per write, 3% on `printing`, until it no longer did. `rt.c`'s writable symbols: 21, from 107. Left: process-wide (`fk_true` and its kin, the signal handlers, `page_size`, the environment's flags, a compiled program's nullary table, the fatal hook); `last_rt`, until step 6; and three function-local statics, `fk_p_getline`'s buffer, `verify_marks`'s and `prim_values`, which two sessions on two threads would share.

5. `FkCompiler`, a file at a time, `check.c` first. Done, 2026-10-30, all at once: 118 variables in 11 files. Each file's own are a struct of its own (`CheckState` and the rest, `ST->x` in the file); `funk.h`'s 18 extern ones are `CompilerShared` (`CS->x`); the session's thread allocates them, from `const` templates, and reaches them through `FkShared`'s `cc`, from the stack. Declarations were found in clang's AST, and uses by the compiler's errors with the declarations removed; 9 type definitions moved above the structs that use them. Kept global: the session object itself (`driver.c`'s `session`), and `wild_pat` and `parse.c`'s `pn`, never written. Generated C is byte-identical (4 benchmarks); interpreted +0.3% (geometric mean); a session starts in 7.0 ms, 10.5 MB, against 6.6 ms and 9.9 MB. `libfunk`'s writable symbols: 28, from 288.

6. The registry. Done, 2026-10-30: a table of live sessions, up to 256, by id. The signal handler finds a fault's session by the stack slot holding the address; it is installed with the first session and removed with the last, so sessions may end in any order. A stable pointer carries its session's id in bits 40 and up: a queued callback claims its own session's ring from any thread, a direct one checks that it runs on its session's thread and inside its slot (the stack-switching risk above), and another session's pointer is a runtime error. Set once per process: `page_size`, the environment's flags, `fk_true` and its kin, the primitives' closures. `funk_new` makes any number of sessions; `funk_free` returns the runtime's memory and the stack's slot. The compiler's memory goes too, done 2026-10-30: each `xmalloc` block has a 16-byte header on its session's list (`util.c`), and the session frees the list as it ends; a session holds 110,000 blocks, so the headers cost 2.0 MB of its 11.7. An arena would also need a header, for `xrealloc`'s old size, and could not free. Strings the API returns are copied to plain `malloc` memory, which hosts free. Checked with Guard Malloc (`libgmalloc`): no access to freed memory in `embed/session`, `embed/sessions` or `hosts/clap`; and with AddressSanitizer, across the suite and `hosts/clap` (with ASan's library in `DYLD_INSERT_LIBRARIES`, as the test host is not built with it), with no report. Not yet: glue a session loads with `$CC` is shared by path, so two sessions that `funk_provide` one name with different addresses bind the last one.

7. Tests. Done, 2026-10-30. `embed/sessions`: two sessions define `x` differently and evaluate at once on two threads, 8 collections each; each one's output reaches its own callback; one's `StablePtr` is refused by the other; they end out of order, and a later session takes a freed id. Also under `FUNK_GCSTRESS=1`, and run by hand under ThreadSanitizer (`-DFUNK_SANITIZE=thread`), with no report. `embed/globals`: `libfunk`'s writable symbols, from its sources at `-O0`, where clang merges none, against `tests/embed/globals.allow`. The list: the builtin nullaries (`fk_true` and its kin), the fatal hook, set once or by the host; the environment's flags, `page_size`, `once`, `prim_values`, a compiled program's `nullary_table`, set once; the registry (`sessions`, `registry_lock`, `nlive`, `prev_segv`, `prev_bus`) and `thread_rt`; `wild_pat` and `parse.c`'s `pn`, never written. Mutations: without the stable pointer's session check, and with sessions sharing one compiler, `embed/sessions` fails; a new global fails `embed/globals`.

8. Teardown. Done, 2026-11-23. `fk_stop` freed a session while another thread could still hold it: a queued callback between claim and publish, or `on_fault` scanning the registry. A stale `StablePtr` also reached a later session with the same id; `embed/teardown` crashed on that session's ring before it existed. Now:

   - `inflight`, one count per registry slot, covers an event from claim to publish; `faulting` covers `on_fault`. Both live outside the session, so they are never freed.

   - `fk_stop` clears the slot, then waits for both counts to reach 0 before it frees. The slot's id stays reserved (`ending`) meanwhile.

   - A `StablePtr` carries its id's generation in bits 49 to 63, so an ended session's pointer finds no session. The generation wraps after 32768 sessions in one slot. Bits 24 to 39 hold its slot's generation, since 2026-12-05, so a freed pointer does not reach the slot's next value; bits 0 to 23 the index, up to 16.7M live pointers a session.

   An epoch scheme or hazard pointers would avoid the wait. The wait covers only an event's argument copy, so a count is enough. A reference count inside the session would need the session alive to be counted.

## Unchecked

- Phase 1: whether the undo log can be split by instance, whether `gvals` can be split by namespace, and how much of `driver.c`'s module state (`mods`, `mod_chunks`) assumes one root program.

- Phase 2: the cost of the session argument in compiled programs, if they ever take it; Linux's thread-local cost; whether the queue onto a session's thread adds more than tens of microseconds per call.
