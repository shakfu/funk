# Language design

Decisions behind funk 0.1, with the alternative each one was chosen over. Implementation is in [architecture.md](architecture.md); user-facing behaviour is in the [README](../../README.md).

## Goals

The primary goal is generated C that runs as fast as possible. The goals below are subordinate to it, and a decision that slows generated code must say why. [performance-first.md](performance-first.md) reviews the decisions on this page against that goal; where they conflict, it is the newer record.

- Haskell surface syntax: equations, layout, `::` for annotations, `:` for cons.

- Currying, Hindley-Milner inference, optional signatures.

- `.` for composition and `|>` for pipelines.

- A REPL and native executables from one implementation.

- Small: about 6,900 lines of C and funk.

## Evaluation: strict

Call-by-value, arguments left to right, chosen over call-by-need.

- Laziness needs a thunk and an update for every non-trivial argument, in both backends. That roughly doubles interpreter and runtime size.

- Strictness gives predictable memory use and direct C interop.

Consequences:

- Recursive bindings must be functions. `xs = 1 : xs` would read an uninitialized value, so the checker rejects it. OCaml has the same rule.

- `&&` and `||` short-circuit only when written infix: the parser turns them into `if`. `(&&)` as a value is a strict prelude function.

- Exception: non-recursive `let` and `where` value bindings are memoized thunks, forced on first use. Without this, a `where` binding runs before the guards that protect it. A binding that can act must be a `let` statement in `do`, which runs on its line and is not a thunk; in `where` or `let ... in` it is an error ([typed-effects.md](typed-effects.md), option E). A binding whose right side cannot fail, loop or have an effect is evaluated where it is bound instead; nothing can tell the difference. That covers arithmetic, comparisons and constructors over evaluated variables, which are most loop bindings. Without it, a thunk per binding made the `lazywhere` and `floats` benchmarks 8-11x slower than C; with it they run at 1.0-1.1x. Effects bound by `let` run in binding order, because such bindings are never thunks.

- Infinite lists, `iterate` and `cycle` do not exist.

## Effects: effect arrows

`print`, `putStrLn` and `getLine ()` act when called, and `a >> b` evaluates `a`, then `b`, as in 0.2. Since 0.3, every function arrow carries an effect: `a -> b` does not act by itself, `a ->> b` may. Effects are inferred and checked against signatures, top-level values other than `main` must be pure, and a binding that can act is a `let` statement in `do`, never a lazy `where` or `let ... in` binding. This is option E of [typed-effects.md](typed-effects.md), chosen over Haskell's `IO` (B1) because calls stay direct, at no runtime cost, while types tell the truth. The compared options, the prototype and the measurements are there.

Haskell's `>>` and `print` spellings are kept, so typical `main` code reads the same. Haskell's `IO`-typed code does not port ([haskell-compat.md](haskell-compat.md)).

Top-level values run in dependency order, with `main` moved last unless another binding uses it.

A REPL or host input that is an action, a function with an effect from `()` or an unconstrained variable, is run, as GHCi runs an input of type `IO a`: `hush` alone hushes (stream.md).

A `do` block is syntax for `case`: each statement `p <- e`, or `e` alone, becomes `case e of p -> rest`. `case` evaluates its scrutinee first, so statements run in order, and the rest of the block stays in tail position. A strict primitive `bindNow e (\x -> rest)` was rejected, because the rest would run inside the primitive's C call, one level deeper per statement. Desugaring statements to `>>` had the same problem, since `>>` evaluates the rest as an argument. Without an `IO` type, `<-` accepts any expression: `x <- 1 + 2` is valid. A `let` statement follows the binding rule: lazy if pure, run on its line if it can act.

## Overloading: type classes with dictionary passing

`Eq`, `Ord`, `Show` and `Num` are classes, and users can declare more. Each constraint becomes a dictionary argument. This replaces two 0.1 mechanisms: a `Num` flag on type variables, and structural `==`/`show` over runtime tags. The design and the rejected alternatives are in [type-classes.md](type-classes.md).

Consequences:

- `deriving (Eq, Ord, Show)` is required to compare or print a data type, as in Haskell. Implicit deriving was rejected: it would make every type comparable, including types that hold functions.

- A literal has type `Num a => a` and becomes `fromInt d n` in overloaded code, so it has the right representation at every type.

- Overloaded code would be slower than 0.1's tag dispatch. Specialization removes most of that cost: a call whose dictionaries are all known calls a clone of the function at those types. Inside it, prelude operators at `Int`, `Float` and `Char` become primitive calls.

### Monomorphism restriction

A binding that is not syntactically a lambda does not generalize its constrained variables. Later uses fix them, else a `Num` variable defaults to `Int` at the end of the module. Without this, `n = 1` would take a dictionary and be recomputed at every use. GHC applies the same restriction for the same reason.

Local functions without a signature do not generalize constrained variables either, which goes further than Haskell. They take those types from their uses. When the enclosing function is specialized, they are specialized with it. Generalizing them would leave `where go` loops passing dictionaries at every iteration: `trees` ran 2x slower that way. The cost is that a local function used at two number types needs a signature.

A REPL or host input (`funk_eval`) generalizes its values too, as GHCi's prompt does, so `riff = "0 2"` stays polymorphic for later inputs. Specialization clones the value once per type used, and once at its default types (`Int`, `Float`, `String`) as it is defined, so its errors show at definition and a host's per-window use does not recompute it. GHCi recomputes it at every use. A file keeps the restriction.

A redefinition in a later input does not change code defined before it, as in GHCi. A copy made after the redefinition, of an overloaded function or a value, renames each global its source names to the definition that was current when the source was compiled. Copies found by name (`f@Int`, `map@{...}`, `f@own0`) are reused only when they were made from the current definition.

An input whose values fail as they install, such as `x = 2; y = head []`, is undone whole: its names keep their earlier definitions. Installing them one by one would leave `x` replaced by a definition whose input failed.

A redefined data type is a new type, as in GHCi: the new `T` has none of the old one's instances, and old functions keep the old type. Internally the nth definition is `T#n`; messages print `T`, or `T#n` when two definitions of `T` meet in one error.

A top-level function generalizes, as in Haskell, float and string literals included. Until 2026-11-09 its open literals became `Float` or `String` first, for unboxed code; specialization gives that already: all 25 benchmarks emit the same C without the rule ([tidal-comparison.md](tidal-comparison.md) L4).

## Equality and ordering at runtime

Instances for `Int`, `Float` and `Char` call primitives that compare tagged words. Derived instances compare field by field, through the fields' instances, and order constructors by declaration order: `False < True` and `[] < (x:xs)`, as in Haskell. The REPL falls back to the structural `show` in `rt.c` for a result type that has no `Show` instance.

## Strings: packed, not `[Char]`

`String` is a builtin packed type, with `pack` and `unpack` to and from `[Char]`. This breaks Haskell's `String = [Char]`, chosen for speed while funk has no users: a list costs one 3-word cell per character, and the string functions are single C passes over bytes. See [strings.md](strings.md).

## Prelude names are reserved

A top-level definition or class method whose name the prelude defines is an error, rather than shadowing it as Haskell's module scoping allows. A program then always means the prelude's `map` when it says `map`, and readers need not check for a redefinition. funk has no modules, so there would be no qualified name to reach a shadowed prelude function; type namespaces (`Shape.lookup`) are the way to reuse a name. Local bindings and parameters may shadow prelude names, as in Haskell. The prelude's types and constructors (`Maybe`, `Just`) are reserved likewise. A consequence: adding a function or type to the prelude breaks programs that define that name.

## Syntax choices

- `::` annotates and `:` conses, as in Haskell.

- Forward composition is `>>>` (infixr 1, as in `Control.Arrow`), since `>>` is sequencing.

- `p.x` is field access and `f . g` is composition; whitespace decides, as in GHC's `OverloadedRecordDot`. Fields belong to their type, chosen over Haskell 98's global selectors so that types can share field names. See [records.md](records.md).

- `|>` is infixl 1, like Haskell's `&`, so `xs |> map f |> sum` associates to the left.

- Fixities of built-in operators are fixed in a table. `infixl`, `infixr` and `infix` declarations are top-level only, and an operator keeps its fixity for the rest of the session. The parser installs them by pre-scanning the module's tokens before parsing. The alternative was to parse operator chains flat and re-associate them after the module is read. That supports local fixity declarations, but it needs a second pass over every expression. Haskell programs rarely declare fixities locally.

- The layout rule follows Haskell 2010 section 10.3. The standard's `parse-error(t)` clause is approximated by fixed tokens: `in`, closing brackets, `,`, `then` and `else` close implicit blocks. This covers the forms in `tests/`; other forms that depend on `parse-error(t)` need explicit braces.

## Type signatures

Signature variables are rigid (skolem constants). `f :: a -> b; f x = x` is rejected. A signature variable that unifies with a variable from an enclosing scope is an escape error. funk has no `ScopedTypeVariables`: each signature quantifies its own variables.

A binding with a signature uses that signature for recursive calls, which permits polymorphic recursion.

## Two backends, one semantics

An interpreter gives the REPL, and a compiler to C gives fast executables. Two backends can disagree, so they share as much as possible:

- One front end through closure conversion (`resolve.c`).

- One runtime (`rt.c`): values, application, primitives, `show`, comparison, GC. Compiled programs embed the same source.

- Every run test executes under both backends against one expected output.

Compiling REPL input with `cc` and loading it with `dlopen` was rejected: it adds 50-200 ms per input line and complicates keeping REPL state.

## Runtime representation: uniform tagged words

All values are one machine word: a tagged Int that fits in 63 bits, a tagged Char, or a pointer to a header-prefixed object, which includes the rare Int beyond 63 bits. This was chosen over type-specialized unboxed code because one representation lets both backends share the runtime and its primitives, and lets the GC scan without type information. The costs are a boxed `Float` for every float result in polymorphic code, and a range check wherever an `Int` enters a value word ([typed-backend.md](typed-backend.md#integers)).

## Memory: conservative mark-sweep

The collector scans the funk thread's C stack and registers conservatively. This was chosen over a precise collector because a precise collector needs a shadow stack or stack maps in generated C and in every runtime function that holds a value. The costs:

- Objects cannot move, so the heap is not compacted.

- A word that looks like a pointer keeps an object alive.

## Deep recursion: a large stack

Strict `map` and `foldr` recurse once per list element. funk runs on a thread with a 4 GiB stack that is reserved but committed only as used, and reports overflow as a runtime error. This was chosen over CPS conversion or tail recursion modulo cons, which would complicate both backends. Measured on `count n = 1 + count (n - 1)`, the interpreter uses about 400 bytes per level, or about 2 million levels per GiB. Compiled code uses less.
