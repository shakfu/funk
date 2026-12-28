# Architecture

How funk is built, as of 2026-12-28. The reasons behind each choice are in
[design.md](design.md).

## Pipeline

```text
source --lex.c--> tokens (layout applied)
       --parse.c--> AST, desugared
       --qualify.c--> a module's names prefixed (modules.md)
       --check.c--> SCC groups, inferred types, class constraints
       --elab.c--> dictionaries passed explicitly, specializations
       --lift.c--> local functions only called, made top-level
       --fuse.c--> list pipelines fused into loops
       --ho.c--> calls specialized on function arguments
       --reuse.c--> copies that reuse a consumed list's cells
       --resolve.c--> frame slots, free-variable lists
           |--interp.c--> evaluate (REPL, funk run)
           '--cgen.c----> C source --$CC--> executable
```

`pipeline.c` runs the passes from `check.c` to `resolve.c` for each chunk. Both backends link the same runtime, `rt.c`.

| File | Lines | Role |
|-|-|-|
| `projects/funk/src/lex.c` | 358 | tokenizer, layout rule |
| `projects/funk/src/parse.c` | 2083 | recursive-descent parser, desugaring |
| `projects/funk/src/check.c` | 3358 | data types, classes, SCC analysis, type inference, a chunk's undo |
| `projects/funk/src/pipeline.c` | 286 | a chunk's passes in order; `FK_SKIP`, `FK_DUMP` |
| `projects/funk/src/elab.c`, `elab.h` | 739 | dictionary passing, type-class specialization; the later passes' shared state |
| `projects/funk/src/lift.c` | 326 | lambda lifting |
| `projects/funk/src/fuse.c` | 1190 | fusion of list pipelines into loops |
| `projects/funk/src/ho.c` | 635 | specialization on function arguments |
| `projects/funk/src/reuse.c` | 637 | reuse of list cells, ownership |
| `projects/funk/src/resolve.c` | 248 | closure conversion |
| `projects/funk/src/qualify.c` | 451 | module scope: a module's names prefixed, imports' qualifiers resolved |
| `projects/funk/src/interp.c` | 217 | interpreter |
| `projects/funk/src/cgen.c` | 1536 | C generator |
| `projects/funk/src/ffi.c` | 578 | foreign-import glue; the interpreter's compile, cache and load |
| `projects/funk/src/rt.c`, `rt.h` | 3190 | values, GC, apply, `show`, compare, primitives |
| `projects/funk/src/prims.def` | 175 | primitive table: C name, funk name, arity, type, whether it can fail |
| `projects/funk/src/driver.c`, `libfunk.h` | 975 | the library's api: prelude, files, backends, REPL input |
| `projects/funk/cli/main.c` | 334 | command line and REPL loop, over `libfunk.h` only |
| `projects/funk/cli/input.h` | 295 | lines into inputs, and installed files, for `funk` and `funk-live` |
| `projects/funk/src/util.c`, `funk.h` | 887 | allocation, interning, maps with undo, AST types |
| `lib/prelude.fk` | 640 | standard functions in funk |
| `projects/funk/tools/embed.c` | 41 | embeds `rt.c`, `rt.h` and the prelude into the binary |
| `CMakeLists.txt` | 105 | the build; `Makefile` is a frontend to it |

## Lexing and layout (`lex.c`)

The tokenizer marks each token that starts a line. A second pass applies the layout rule with a context stack. Each implicit context records:

- its column;

- the bracket depth at which it opened (`)`, `]` and `,` close it);

- pending `if` count (`then` and `else` close inner blocks);

- whether it is a `let` block, plus a count of `let` blocks closed before their `in` arrived. This stops `in` from closing an enclosing block after indentation already closed the `let`.

Virtual braces (`T_VLBRACE`, `T_VRBRACE`) are distinct token kinds, so an explicit `}` cannot close a layout block. A `{` that does not follow `let`, `where` or `of` is a record brace and nests like `(`.

A `.` with no space before it and a lowercase name directly after it is one `T_FIELD` token: `p.x`, `(.x)`, `Shape.area`.

## Parsing and desugaring (`parse.c`)

Expressions use precedence climbing. Fixities come from the built-in table `fixities`, overridden by `user_fixities`. Before parsing a module, `prescan_fixities` installs every fixity declaration in it, so an operator can be used above its declaration. `main.c` undoes them with a failed REPL input. The parser emits a small core:

| Source | Core |
|-|-|
| `f p1 p2 = ...` (several clauses) | `\$a0 $a1 -> case $a0 $a1 of ...` |
| guards, `where` | `Rhs` on a case alternative; zero-scrutinee case if needed |
| `a && b`, `a \|\| b` | `if` |
| `x op y` | `op x y` |
| `(op e)`, `(e op)` | `flip op e`, `op e` |
| `[a, b]`, `"ab"` | cons chains |
| `do { p <- e; e2; let ds; e3 }` | `case e of p -> case e2 of _ -> let ds in e3` |
| `[a..b]`, `[a, b..c]` | `enumFromTo`, `enumFromThenTo` |
| `(p1, p2) = e` | `$p = e` plus one `case $p of` binding per variable |

`case` takes several scrutinees, so multi-argument clauses need no tuple. A failed pattern, or a fallthrough past every guard, moves to the next alternative, which gives Haskell's clause semantics.

Generated names start with `$`, which user identifiers cannot contain.

## Checking (`check.c`)

`compile_chunk` (`pipeline.c`) processes one module or REPL input:

1. Register data types and constructors. Constructor ids are shared with the runtime table `fk_cons`. `deriving` was already expanded by the parser into instance declarations.

2. Register classes and instances. A class gets a dictionary constructor `$D.C`, one selector per method, and one per superclass. Default methods become bindings `$def.C.m`. Each instance method becomes a binding `$m.C.T.m` whose given type is the method type at the instance.

3. Add a global for each binding.

4. Split top-level, `let` and `where` binding groups into strongly connected components (Tarjan) in dependency order. Free-name analysis respects shadowing. A recursive component that contains a non-lambda is an error.

5. Infer each component. Record construction and record patterns are rewritten to positional form here. Field access and record update wait until the record's type is known, then become `case` (see [records.md](records.md#resolution)); backends never see them.

6. Default remaining `Num` variables to `Int`, report other open constrained variables as ambiguous, and move `main` last.

7. Elaborate each binding (`elab.c`), run the optimizing passes (lift, fuse, ho, reuse), then build each new instance's dictionary `$dict.C.T`. Selectors, dictionaries and specializations go to `Chunk.raw`.

8. Run `resolve_top` on each binding.

9. Warn about each `case` whose alternatives do not cover every constructor. This uses Maranget's usefulness algorithm, extended to return an unmatched pattern. An alternative counts only if one of its guards cannot fail. Int and Char literals count as infinite domains.

On any error the chunk rolls back: name maps through an undo log, and global, constructor and type tables by truncation. A failed REPL line leaves no trace.

Inference:

- Types are mutable union-find variables or constructor applications.

- A binding's body is checked against its expected type (a signature's rigid instance, or the binding's variable), not inferred and then unified. `check` pushes the expected type into lambdas, `let`, `if`, `case` alternatives and constructor arguments, so a mismatch is reported at the innermost expression with the wrong type, with the signature's types already known. Other expressions are inferred and unified at their own location. Infix applications are located at their left operand.

- Rigid variables print with their signature names in messages; other variables are lettered, skipping those names.

- Each variable has a `level`. Generalization marks variables above the current level as `GENERIC` in place; instantiation copies them.

- A variable carries `cls`, a bitmask of the classes it must be an instance of, closed under superclasses. Binding it to a constructor type looks up an instance for each class, and the instance context adds classes to the type's arguments.

- `skolem` marks rigid signature variables. A skolem's level detects escape, using the same check that adjusts levels during unification. A skolem's classes are fixed by its signature.

- Every integer literal records its type. Resolution later rewrites literals whose type is `Float` into float literals.

- Every expression, lambda parameter (`Lambda.ptypes`), pattern and binding records its type, for the typed backend ([typed-backend.md](typed-backend.md)). Specialization clones substitute their concrete types into the copy. With `FK_CHECK_TYPES=1`, the compiler reports any expression left without a type; the test suite runs this on every run test.

- Each variable reference records the instantiated constraints of its scheme (`Expr.preds`). Each binding records the constraints it generalized (`Bind.preds`), in the order `preds_of` gives. Elaboration needs both.

## Elaboration (`elab.c`) and the optimizing passes

A binding with constraints gets one dictionary parameter per constraint, prepended to its lambda. A use gets its dictionaries as leading arguments of the same application, so a call to a known function stays saturated. A dictionary is a parameter in scope, a superclass selector applied to one, or an instance dictionary, applied to its context's dictionaries if it has one. The rewrites that avoid dictionaries at known types are described in [type-classes.md](type-classes.md#performance).

After elaboration, `lift_locals` (`lift.c`) lifts local functions that are only ever called (never passed, returned or partially applied) to top-level functions, with their free local variables as leading parameters; each call passes them. A group is lifted only if no binder in its region rebinds one of those variables, and none of them is a lazy local: as a parameter it would be forced at each call, so a thunk that fails or does not end would run where it was not demanded. `safe q qs = check qs 1 where check ...` calls `safe/check q qs 1`, with no closure.

Then `ho_specialize` (`ho.c`) specializes calls on function arguments. A call to a top-level function whose argument for a function-typed parameter is built from globals, literals, constructors and lambdas gets a copy with the parameter replaced by the argument. Local variables of the call site in the argument become leading parameters of the copy. Outside a lambda the argument must be a value, as substitution would otherwise evaluate it once per use, or where it was not demanded; a lazy local of the call site is refused anywhere in it, as a leading parameter would force it. Arguments may contain `case`, which lambdas with patterns desugar to (`\n _ -> n + 1`). An application of a lambda literal, which substitution creates, is beta-reduced into `case a of p -> body`, which evaluates the argument first and builds no closure. `map (flip primMulInt 3) xs` calls `map@{0=(flip@{0=primMulInt} 3)}`, in which `f x` is a known call. In desugared clauses, the pattern variables bound to that parameter are replaced too. Copies are keyed by the argument's structure, so recursive calls reuse them. Arguments longer than 160 characters as keys are not specialized, so specialization terminates when an argument grows. Global references copied into a body are marked `global_ref`, so a local of the same name cannot capture them. `.` and `>>>` take three parameters in the prelude, which makes `(f . g) x` a saturated, specializable call.

After lambda lifting, `fuse_lists` (`fuse.c`) replaces chains of prelude list functions with a local loop, which is lifted in turn; see [fusion.md](fusion.md). It runs before `ho_specialize`, so the loop's stage functions become direct calls.

Last, `reuse_cells` (`reuse.c`) finds fresh-producing functions and consuming list parameters, and sends calls that pass a fresh list to a consuming parameter to a copy `f@reuseK`. In the copy, scrutinees holding the input's spine are marked `own`, and cgen writes TRMC output cells into the cells matched from them. Before that, an alternative's `C x1 .. xn` that rebuilds the cell it matched becomes the scrutinee. See [reuse.md](reuse.md).

For the compiler's developers, `FK_SKIP=lift,fuse,ho,reuse` turns those passes off; `make test` runs each `tests/run`, `tests/lib` and `examples` program that way too (mode `plain`), against the optimized programs' expected output. `FK_DUMP=pass,...` prints a chunk's bindings after each pass named, as source (`pipeline.c` lists the passes). `FK_CHECK_TYPES=1` checks after each pass from `elab` on that every expression has a type.

Installation runs in three steps per chunk, in both backends: function closures, then dictionaries (superclasses first), then top-level values. Dictionaries refer to method functions, and values may use dictionaries.

## Closure conversion (`resolve.c`)

Every lambda gets a flat frame: parameters in slots `0..n-1`, then one slot per variable bound by `let`, `where` or a pattern in its body. A variable of an enclosing lambda becomes a free variable. It is copied into the closure at creation, and lambdas in between capture it too.

Each variable reference resolves to `LOCAL slot`, `FREE index` or `GLOBAL index`. A reference to a binding whose right side is a lambda also records that `Lambda` (`known`), so backends can call it directly.

Frames never outlive their call, so both backends keep them on the C stack. Top-level values become zero-parameter lambdas (`Bind.init`), run once.

A non-recursive local binding also gets a zero-parameter lambda (`Bind.thunk`), unless its right side can be evaluated early without any visible difference (`eager`). That holds for literals, constructors, lambdas, variables that are not themselves thunks, total primitives (arithmetic, comparisons, `div` by a non-zero literal), full calls of global functions whose bodies are such expressions under their parameters (`eager_fn`: `max` at `Int`), and `if` over them. A function that calls itself, directly or not, or calls a parameter, is not eager, since it might not terminate. Backends allocate a `K_THUNK` in the slot of a lazy binding, and references to it (`Expr.lazy`) call `fk_force`.

## Runtime (`rt.c`)

A value `V` is one word:

| Low bits | Meaning |
|-|-|
| `...1` | Int, 63-bit |
| `..10` | Char |
| `..00` | pointer to an object |

Objects start with an 8-byte header `{kind, n, aux}`:

| Kind | Layout |
|-|-|
| `K_CON` | `aux` = constructor id, `n` fields |
| `K_FLOAT` | one `double` |
| `K_CLOSURE` | `aux` = arity; code pointer, info pointer, `n` free variables |
| `K_PAP` | `aux` = held argument count; closure, held arguments |
| `K_THUNK` | closure layout, arity 0; after forcing, code is 0, info holds the value, free variables are cleared |
| `K_STR` | `aux` = byte length; the bytes follow, NUL-terminated. Not scanned by the collector |
| `K_INT64` | an `Int` that does not fit in a 63-bit tagged word follows. Not scanned by the collector |

Nullary constructors, constructor functions and primitive closures are static objects outside the GC heap, so `b == fk_true` tests a Bool. Generated C defines the nullary ones as a `static const` table, `fk_nullaries`, which the runtime adopts before `fk_init`, so clang sees a constant constructor's id instead of a load through `fk_cons`.

All code has the signature `V code(V self, V *args)`. `fk_apply` handles the three call cases: exact arity calls the code, too few arguments builds a PAP, and too many applies the result to the rest. Interpreted closures use `interp_entry` as their code and the `Lambda` as their info, so the runtime does not distinguish them from compiled closures.

### GC

Non-moving conservative mark-sweep:

- Objects up to 32 words live in 1 MiB aligned chunks, one object size per chunk. Chunks are carved in order from one reserved address range (64 GiB, `MAP_NORESERVE`, halved until the reservation succeeds). Mapping any word to its object is a mask and one division, and handles interior pointers.

- Larger objects are kept in a sorted array of separate allocations.

- Roots: the funk thread's stack from the current frame to its base, registers spilled by `setjmp`, and registered arrays (the globals).

- Every word of a live object is scanned, so the collector needs no per-kind layout.

- Collection runs when allocation since the last GC exceeds max(128 MiB, 2x live bytes). Each collection scans the whole stack, which deep recursion makes large, so fewer collections are faster, at about twice the peak memory of max(32 MiB, live). Allocation pops a free list inline; collection and new chunks are out of line.

- Marking is incremental, snapshot at the beginning ([realtime.md](realtime.md)). A cycle starts with a pause that scans the roots and snapshots the stack, making its older pages read-only so a write copies its page first, then marks in steps of at most 0.4 ms, one per MiB allocated. Objects allocated during a cycle are marked; three writes that overwrite a heap pointer shade the old value first (`FK_SHADE`): a thunk's update, and a reused cell's head and tail.

- Sweeping is lazy. Each size class keeps a list of unswept chunks in address order, and allocation that finds its free list empty sweeps the next one, except while marking. A chunk whose objects were all marked only has its marks cleared. A chunk with none marked becomes the size class's bump region when the last one is used up, without a write to its dead objects; `find_obj` treats a bump region's unallocated rest as free, since a reused chunk's holds dead headers. Sweeping finishes, in steps, before the next cycle marks. Large objects are swept when a cycle ends.

- `FUNK_GCSTATS=1` prints each cycle's pauses and a summary at exit. `FUNK_GCSTRESS=1` runs short cycles constantly and checks at each cycle's end that every reachable object is marked, for testing.

`fk_run` starts the program on a thread with a 4 GiB `MAP_NORESERVE` stack. That fixes the stack bounds for scanning. A 16 MiB inaccessible region lies below the stack. The interpreter and the runtime check the stack (`FK_STACK_CHECK`) and report overflow as an error the REPL recovers from. Generated code has no check: overflowing it faults on the guard region, and a handler on an alternate signal stack reports the overflow and exits.

The collector skips tagged words before looking up an object, does not scan `Float` boxes, and marks dead objects free without zeroing them. Every allocation overwrites its whole payload before the next allocation.

## Interpreter (`interp.c`)

`eval(expr, frame, self, tail)` loops over `let`, `if` and `case` without recursing. For a saturated call in tail position to an interpreted closure whose frame fits, it writes the arguments into the current frame and returns 0, and `run` restarts with the new body. Tail calls therefore run in constant stack, including mutual recursion. Other saturated interpreted calls go to `run` directly instead of through `fk_apply`.

## C generator (`cgen.c`)

Output: the embedded runtime source, a global array `G`, one `static V fn_N(V self, V *a)` per lambda, and `program()`, which registers constructors and initializes globals in dependency order.

- Frame slots become locals `lN`; free variables are `FK_FREE(self, i)`. A slot or expression whose type is `Int`, `Float`, `Char`, `Bool` or a pointer (`Ptr`, `FunPtr`, `StablePtr`) is a C `int64_t`, `double`, `int32_t`, `bool` or `void *`, and the C types of foreign imports take the representation of `Int` or `Float`; conversions to and from `V` are inserted where representations meet: parameters, results, data fields, closures and unknown calls. Primitives on scalars are C operators.

- Arguments go into temporaries in order before each call, since C leaves argument evaluation order unspecified.

- Saturated calls to known lambdas, primitives and constructors are direct C calls; everything else goes through `fk_apply`.

- Typed primitives on `Int`, `Float` and `Char` are `static inline` functions in `rt.c` (`fk_i_addi`, `fk_i_mod`, ...), so the C compiler inlines them. A condition that is such a comparison becomes a C comparison (`fk_b_ltw`), without building a `Bool`.

- Only code reachable from the program's top-level values is emitted. They run at startup whether used or not, so they are the roots, `main` among them.

- A self call in tail position assigns the parameters and jumps to `top`.

- Tail recursion modulo cons: a function whose tail result is a constructor with a self call as its last argument (`x : map f xs`) is a loop. Its results go through `dst`, which starts at `&head` and then points at the last field of the latest cell; the cell is allocated with a placeholder there. Building a list therefore takes constant stack, which also keeps the collector's stack scan short. See [memory.md](memory.md).

- Tuple results: a worker whose every tail position builds a tuple, or jumps to `top`, returns the components in a C struct `R_N`, each in its own representation. A `case` on a call of it binds the components from the struct; any other use boxes it (`box_N`), as does its wrapper. `pair` in `bench/game/nbody.fk` allocated a tuple per call.

- A case alternative becomes a pattern test, then bindings, then guards. A failure jumps to the next alternative's label.

- Constructor tag tests are skipped for single-constructor types. A test for a nullary constructor compares the value with its `fk_nullaries` object, and so does a test for a type's only other constructor beside one or two nullary ones (`:`, `Just`); others read the id from the header (`con_test`).

`funk build` writes the C to a temporary file and runs `$CC -O2 -o OUT FILE.c -lm -lpthread`.

## Modules (`qualify.c`, `driver.c`)

`import a.b` reads `a/b.fk` beside the importing file, then in each `-M` directory. The parser stops after a file's header (`parse_begin`), so that the imports, whose fixities the body needs, are compiled first; `parse_finish` parses the rest. `driver.c` compiles each module once per session, keyed by `realpath`, before the files that import it. Each module is a chunk, and `cgen_program` receives the prelude, the modules in dependency order, then the program. The parser joins `q.x`, `q.X` and `q.op` into one token when `q` is an import's qualifier. `qualify.c` then renames a module's top-level values, types, constructors and classes to `prefix.name`, and `q.name` to the imported module's `prefix.name`. The program's own names and the prelude's stay unqualified. See [modules.md](modules.md).

## REPL (`driver.c`, `projects/funk/cli/main.c`)

`projects/funk/cli/main.c` reads lines and `:` commands; `funk_eval` in `driver.c` compiles and runs each. Each input is a chunk. `is_decl_text` classifies it: `data`, a signature, or `=` at bracket depth 0 before any expression keyword means a declaration. An expression is compiled as a binding named `$it`, printed unless it is `()`, then aliased to `it`. Compile errors and runtime errors both return to the prompt through `longjmp`.

## Build and tests

The CMake build compiles `projects/funk/tools/embed` first, then `libfunk.a` from `projects/funk/src/`, then the `funk` executable from `projects/funk/cli/main.c`. The functions of `libfunk.h` above its "Tools" line are stable, and a process may hold several sessions, each on its own thread ([embedding.md](../embedding.md)). `projects/funk/tools/embed` inlines the local `#include`s of `rt.c` and embeds the result, plus `lib/prelude.fk`, as C arrays in `build/projects/funk/embedded.c`. `tests/CMakeLists.txt` registers one ctest test per check; `tests/check.sh` runs each and documents what it checks.
