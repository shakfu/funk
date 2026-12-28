#!/bin/sh
# One test of the suite; CMakeLists.txt lists them for ctest. FUNK is the
# funk binary. Each test has its own directory and foreign-import cache,
# so tests run in parallel. Exit status 0 is a pass.
#
#   check.sh run FILE MODE [FLAGS]  FILE's output, with stdin from FILE.stdin if present,
#                                   must equal FILE.expected. MODE is one of
#                                   interp, compiled: the backend
#                                   plain: interp with FK_SKIP=lift,fuse,ho,reuse, so the passes
#                                     after inference cannot change the output
#                                   stress-interp, stress-compiled: the same under FUNK_GCSTRESS=1
#                                   tsan-compiled: stress-compiled, built with -fsanitize=thread;
#                                     any ThreadSanitizer report fails
#                                   types: every expression has a type (FK_CHECK_TYPES)
#                                   wall: the C compiles without warnings under -Wall -Wextra
#                                   reuse, fuse: the reuse copies (@reuseK, @ownK) emitted without
#                                     fusion, or the fused loops, equal FILE.reuse or FILE.fuse
#                                   report: funk emit-c --opt-report FILE equals FILE.report
#                                   gcstats: FUNK_GCSTATS=1 reports each cycle and a summary
#                                   FLAGS (-I, -L, -l, -M) go to funk run and funk build;
#                                     -M also to funk emit-c
#   check.sh kernels FILE HOST [ARGS]
#                                   funk emit-c --kernels FILE computes no address through
#                                   uintptr_t, and compiles under -Wall -Wextra, with the
#                                   libraries its link line names, into a shared library with
#                                   no undefined symbols and no exported fk_ name;
#                                   HOST.c, built with ARGS and $HOST_CFLAGS (a sanitizer) and
#                                   given its path, prints HOST.expected, with
#                                   $NOALLOC_LIB inserted if set; a HOST.fk runs
#                                   with ARGS, interpreted and compiled, with $KERNELS the path
#   check.sh error FILE [FLAGS]     funk run FILE fails, and its output contains the text
#                                   after "-- expect: " on FILE's first line
#   check.sh repl FILE              the REPL's output for FILE equals FILE without .in, .expected
#   check.sh cli STATUS OUTPUT ARGS funk ARGS exits with STATUS, and prints OUTPUT first
#                                   unless OUTPUT is -
#   check.sh plugins LOADER A B FILE [ARGS]
#                                   LOADER runs FILE in the modules A and B, which embed
#                                   libfunk and export only plugin_run, and prints
#                                   FILE.expected; each module compiles its own glue
#   check.sh exports BIN            BIN, a module linking libfunk, exports no name but
#                                   funk_*, plugin_run and the toolchain's _ names
cd "$(dirname "$0")/.." || exit 1
: "${FUNK:?FUNK must name the funk binary}"
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
export XDG_CACHE_HOME="$tmp/cache" # foreign-import glue, compiled afresh

fail() {
  echo "FAIL: $1"
  [ -n "${2:-}" ] && sed 's/^/    /' "$2" | head -40
  exit 1
}
same() { diff "$1" "$2" >"$tmp/diff" 2>&1 || fail "output differs from $1" "$tmp/diff"; }

kind=$1
shift
case $kind in
run)
  f=$1 mode=$2
  shift 2
  base=${f%.fk}
  in=/dev/null
  [ -f "$base.stdin" ] && in=$base.stdin
  build() { "$FUNK" build "$f" -o "$tmp/exe" "$@" >"$tmp/cc" 2>&1 || fail "funk build" "$tmp/cc"; }
  mods= prev= # FLAGS' -M DIR, for emit-c
  for a in "$@"; do
    case $prev in -M) mods="$mods -M $a" ;; esac
    case $a in -M?*) mods="$mods $a" ;; esac
    prev=$a
  done
  case $mode in
  interp)
    "$FUNK" run "$f" "$@" <"$in" >"$tmp/out" 2>&1
    # loaded glue reaches the runtime through pointers, not symbols (ffi.c, GLUE_NAMES)
    for so in "$tmp"/cache/funk/ffi/*.so; do [ -f "$so" ] && nm -u "$so" | grep 'fk_'; done >"$tmp/syms"
    [ -s "$tmp/syms" ] && fail "foreign-import glue imports runtime symbols" "$tmp/syms" ;;
  plain) FK_SKIP=lift,fuse,ho,reuse "$FUNK" run "$f" "$@" <"$in" >"$tmp/out" 2>&1 ;;
  stress-interp) FUNK_GCSTRESS=1 "$FUNK" run "$f" "$@" <"$in" >"$tmp/out" 2>&1 ;;
  compiled) build "$@" && "$tmp/exe" <"$in" >"$tmp/out" 2>&1 ;;
  stress-compiled) build "$@" && FUNK_GCSTRESS=1 "$tmp/exe" <"$in" >"$tmp/out" 2>&1 ;;
  tsan-compiled)
    CC="${CC:-cc} -g -fsanitize=thread" build "$@"
    # TSan rejects the address layout of Linux kernels with high mmap randomization
    norand=
    if command -v setarch >/dev/null 2>&1; then norand="setarch $(uname -m) -R"; fi
    FUNK_GCSTRESS=1 TSAN_OPTIONS="halt_on_error=1 exitcode=66 log_path=$tmp/tsan" $norand "$tmp/exe" <"$in" >"$tmp/out" 2>&1
    if ls "$tmp"/tsan.* >/dev/null 2>&1; then cat "$tmp"/tsan.* >"$tmp/report"; fail "ThreadSanitizer report" "$tmp/report"; fi ;;
  types)
    # shellcheck disable=SC2086
    FK_CHECK_TYPES=1 "$FUNK" emit-c "$f" $mods -o /dev/null 2>"$tmp/types" || fail "funk emit-c" "$tmp/types"
    if grep -q untyped "$tmp/types"; then fail "expressions without a type" "$tmp/types"; fi
    exit 0 ;;
  wall)
    # shellcheck disable=SC2086
    "$FUNK" emit-c "$f" $mods -o "$tmp/w.c" || fail "funk emit-c"
    inc= # FLAGS' -I DIR only: -L is unused with -c, which -Werror would fail
    while [ $# -gt 0 ]; do
      case $1 in -I) inc="$inc -I $2"; shift ;; -I*) inc="$inc $1" ;; esac
      shift
    done
    # overflow.fk recurses forever on purpose
    # shellcheck disable=SC2086
    ${CC:-cc} -O2 -Wall -Wextra -Wno-unused-parameter -Wno-infinite-recursion -Werror $inc -c -o /dev/null "$tmp/w.c" >"$tmp/cc" 2>&1 ||
      fail "warnings in the generated C" "$tmp/cc"
    exit 0 ;;
  reuse)
    FK_SKIP=fuse "$FUNK" emit-c "$f" -o "$tmp/c" || fail "funk emit-c"
    grep '^static .* w_[0-9]*(.*) { /\* .*@\(reuse\|own\)[0-9]* \*/$' "$tmp/c" | sed 's|.*/\* ||; s| \*/$||' | LC_ALL=C sort >"$tmp/out"
    same "$base.reuse" "$tmp/out"
    exit 0 ;;
  fuse)
    "$FUNK" emit-c "$f" -o "$tmp/c" || fail "funk emit-c"
    # a fused loop's name ends in its id, or in its reuse copies' suffixes
    grep '^static .* w_[0-9]*(.*) { /\* .*/\$f[0-9]*\(@\(reuse\|own\)[0-9]*\)* \*/$' "$tmp/c" | sed 's|.*/\* ||; s|/\$f.*||' | LC_ALL=C sort -u >"$tmp/out"
    same "$base.fuse" "$tmp/out"
    exit 0 ;;
  report)
    # lambda ids shift with the prelude
    "$FUNK" emit-c --opt-report "$f" >"$tmp/r" 2>&1 || fail "funk emit-c --opt-report" "$tmp/r"
    sed -E "s|^$f:||; s/[$]f[0-9]+/\$f/g" "$tmp/r" >"$tmp/out"
    same "$base.report" "$tmp/out"
    exit 0 ;;
  gcstats)
    build "$@"
    FUNK_GCSTATS=1 "$tmp/exe" <"$in" >/dev/null 2>"$tmp/stats"
    grep -q '^gc 1: start .* ms, [0-9]* steps (max .* ms), finish .* ms, mark .* ms in all, live .* MiB, heap .* MiB$' "$tmp/stats" &&
      grep -q '^gc: [0-9]* cycles, pause max .* ms (start .*, mark step .*, finish .*, sweep step .*), total .* ms, [0-9]* forced; lazy sweep [0-9]* chunks' "$tmp/stats" ||
      fail "FUNK_GCSTATS output" "$tmp/stats"
    exit 0 ;;
  *) fail "unknown mode $mode" ;;
  esac
  same "$base.expected" "$tmp/out" ;;
kernels)
  f=$1 host=$2
  shift 2
  "$FUNK" emit-c --kernels "$f" -o "$tmp/k.c" 2>"$tmp/cc" || fail "funk emit-c --kernels" "$tmp/cc"
  libs=$(sed -n '1s|^/\* link: \(.*\) \*/$|\1|p' "$tmp/k.c") # the libraries the kernels need
  [ -n "$libs" ] || fail "no link line" "$tmp/k.c"
  undef=-Wl,--no-undefined dl=-ldl # a runtime symbol left in a kernel fails the link
  [ "$(uname)" = Darwin ] && undef= dl= # its linker rejects undefined symbols by default
  ${CC:-cc} -O2 -fPIC -shared -Wall -Wextra -Wno-unused-parameter -Werror $undef -o "$tmp/k.so" "$tmp/k.c" $libs >"$tmp/cc" 2>&1 ||
    fail "the kernels' C" "$tmp/cc"
  # an address added through integers loses provenance, and clang stops vectorizing
  sed -n '/---- generated kernels ----/,$p' "$tmp/k.c" | grep -n 'uintptr_t)' >"$tmp/casts" && fail "an address computed through uintptr_t" "$tmp/casts"
  nm -g "$tmp/k.so" | awk '$2 ~ /^[TDBSR]$/ {print $3}' | sed 's/^_//' | grep '^fk_' >"$tmp/syms" && fail "runtime names exported" "$tmp/syms"
  case $host in
  *.fk) # with ARGS, interpreted and compiled; $KERNELS names the library
    # shellcheck disable=SC2086
    KERNELS=$tmp/k.so "$FUNK" run "$host" "$@" $dl >"$tmp/out" 2>&1
    same "${host%.fk}.expected" "$tmp/out"
    # shellcheck disable=SC2086
    "$FUNK" build "$host" -o "$tmp/exe" "$@" $dl >"$tmp/cc" 2>&1 || fail "funk build" "$tmp/cc"
    KERNELS=$tmp/k.so "$tmp/exe" >"$tmp/out" 2>&1
    same "${host%.fk}.expected" "$tmp/out"
    exit 0 ;;
  esac
  # shellcheck disable=SC2086
  ${CC:-cc} -O2 -g ${HOST_CFLAGS:-} -Wall -Wextra -o "$tmp/host" "$host" "$@" $dl >"$tmp/cc" 2>&1 || fail "$host" "$tmp/cc"
  norand= # as tsan-compiled: TSan rejects some Linux kernels' address layout
  if command -v setarch >/dev/null 2>&1; then norand="setarch $(uname -m) -R"; fi
  insert= # $NOALLOC_LIB, set here: macOS drops DYLD_ variables on starting sh
  if [ -n "${NOALLOC_LIB:-}" ]; then
    if [ "$(uname)" = Darwin ]; then insert="env DYLD_INSERT_LIBRARIES=$NOALLOC_LIB"; else insert="env LD_PRELOAD=$NOALLOC_LIB"; fi
  fi
  TSAN_OPTIONS="halt_on_error=1 exitcode=66" $insert $norand "$tmp/host" "$tmp/k.so" >"$tmp/out" 2>&1
  same "${host%.c}.expected" "$tmp/out" ;;
error)
  f=$1
  shift
  want=$(head -n 1 "$f" | sed 's/^-- expect: //')
  # the subshell reports an abort, as cbthread.fk's, to /dev/null
  if ("$FUNK" run "$f" "$@" </dev/null >"$tmp/out" 2>&1; exit $?) 2>/dev/null; then fail "expected a failure" "$tmp/out"; fi
  grep -qF -- "$want" "$tmp/out" || { echo "want: $want" >>"$tmp/out"; fail "message" "$tmp/out"; } ;;
repl)
  "$FUNK" <"$1" 2>&1 | sed "s|$PWD/||g" >"$tmp/out" # funk's own lib/, in a message
  same "${1%.in}.expected" "$tmp/out" ;;
cli)
  want=$1 out=$2
  shift 2
  "$FUNK" "$@" >"$tmp/out" 2>&1
  got=$?
  [ "$got" -eq "$want" ] || { echo "exit $got, wanted $want" >>"$tmp/out"; fail "funk $*" "$tmp/out"; }
  [ "$out" = - ] || [ "$(head -n 1 "$tmp/out")" = "$out" ] || fail "funk $*: first line, wanted $out" "$tmp/out" ;;
plugins)
  loader=$1
  shift
  "$loader" "$@" >"$tmp/out" 2>&1
  same "${3%.fk}.expected" "$tmp/out"
  n=$(ls "$tmp"/cache/funk/ffi/*.so 2>/dev/null | wc -l)
  [ "$n" -eq 2 ] || fail "$n glue libraries, wanted one per module" ;;
exports)
  if nm -g "$1" | awk '$2 ~ /^[TDBSR]$/ {print $3}' | sed 's/^_//' | grep -Ev '^(_|funk_|plugin_run$)' >"$tmp/syms"; then
    fail "names exported besides funk_*" "$tmp/syms"
  fi ;;
*) fail "unknown kind $kind" ;;
esac
