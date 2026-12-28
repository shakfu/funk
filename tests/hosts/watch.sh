#!/bin/sh
# funk-live --watch (projects/funk-live/watch.h), in real time: each save
# plays what changed in it. Waits for each message, so a slow machine only
# takes longer.
#   watch.sh FUNK_LIVE
live=$1
tmp=$(mktemp -d) || exit 1
f=$tmp/set.fk
trap 'kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; rm -rf "$tmp"' EXIT
fail() { echo "FAIL: $1"; cut -c1-160 "$tmp/err"; tail -5 "$tmp/out" | cut -c1-200; exit 1; }
# waitfor FILE PATTERN: a line after the last mark matches
waitfor() {
  i=0
  until tail -n "+$(($(cat "$tmp/mark.$1") + 1))" "$tmp/$1" | grep -q -e "$2"; do
    i=$((i + 1)); [ $i -gt 300 ] && fail "no \`$2\` in $1: $3"
    kill -0 "$pid" 2>/dev/null || fail "funk-live ended: $3"
    sleep 0.1
  done
}
mark() { for s in out err; do wc -l <"$tmp/$s" | tr -d ' ' >"$tmp/mark.$s"; done; }
without() { tail -n "+$(($(cat "$tmp/mark.out") + 1))" "$tmp/out" | grep -q -e "$1" && fail "still \`$1\`: $2"; }
save() { mark; cat >"$tmp/new" && mv "$tmp/new" "$f"; } # as an editor that replaces the file

touch "$tmp/out" "$tmp/err"
save <<'EOF'
-- a set
import control (..)

kick = "bd"
loud = 0.8

d1 $ s kick
  # gain loud

d2 $ stack [
  s "sn",
  s "cp"
]
d3 $ s "hh*2"
EOF
"$live" --print --cycle 200 --dirt 57120 --watch "$f" </dev/null >"$tmp/out" 2>"$tmp/err" &
pid=$!
waitfor err '5 of 5 blocks evaluated' 'the first load'
for x in 'gain=f:3f4ccccd.*s=s:bd' 's=s:sn' 's=s:cp' 's=s:hh'; do waitfor out "$x" 'the first load'; done

# one line changed: only its block
save <<'EOF'
-- a set
import control (..)

kick = "bd"
loud = 0.8

d1 $ s kick
  # gain loud

d2 $ stack [
  s "sn",
  s "cp"
]
d3 $ s "ho*2"
EOF
waitfor err '1 of 5 blocks evaluated' 'one block'
waitfor out 's=s:ho' 'one block'

# a definition changed: also what uses it. d3 is gone: silent
save <<'EOF'
import control (..)

kick = "drum"
loud = 0.8

d1 $ s kick
  # gain loud

d2 $ stack [
  s "sn",
  s "cp"
]
-- d3 $ s "ho*2"
EOF
waitfor err '2 of 4 blocks evaluated' 'a definition'
waitfor err 'd3 silence' 'a definition'
waitfor out 's=s:drum' 'a definition'
mark
waitfor out 's=s:drum' 'd3 silent'
waitfor out 's=s:sn' 'd3 silent'
mark
waitfor out 's=s:drum' 'd3 silent'
without 's=s:ho' 'd3 silent'

# an error names the file's line; the last d1 plays on, and d2, misspelt
save <<'EOF'
import control (..)

kick = "drum"
loud = 0.8

d1 $ s kick
  # gian loud

dd2 $ s "mt"
d4 $ s "mt"
EOF
waitfor err "set.fk:7:5: error: variable not in scope: \`gian\`" 'an error'
waitfor err '2 of 3 changed blocks failed' 'an error'
waitfor out 's=s:mt' 'an error'
mark
waitfor out 's=s:drum' 'an error'
waitfor out 's=s:cp' 'an error'

# definitions alone, in any order: a module, loaded whole, twice
for n in 1 2; do
  save <<EOF
import pattern as p
import control (..)
pat = noise (Only n$n)

data Only = Only String
class Noise a where
  noise :: a -> p.Pattern Controls
instance Noise Only where
  noise (Only x) = s (fromString x)
n$n = "lib$n"
EOF
  waitfor err 'set.fk: loaded' "module $n"
  [ $n = 1 ] && waitfor err 'd2 silence' "module $n" # d1 is pat's now
  waitfor out "s=s:lib$n" "module $n"
done
echo PASS
