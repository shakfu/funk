#!/bin/sh
# An installed funk and funk-live find their files with no option and from any
# directory. The install is moved first, and must name none of the source tree.
#   install.sh CMAKE BUILD
cmake=$1 build=$2 src=$PWD
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
export XDG_CACHE_HOME="$tmp/cache"
fail() { echo "FAIL: $1"; cat "$tmp/log" 2>/dev/null; exit 1; }
"$cmake" --install "$build" --prefix "$tmp/first" >"$tmp/log" 2>&1 || fail install
mv "$tmp/first" "$tmp/a prefix"
PATH="$tmp/a prefix/bin:$PATH"
mkdir "$tmp/work" && cd "$tmp/work" || exit 1

check() { # NAME EXPECTED: log holds the line
  grep -qx -e "$2" "$tmp/log" || fail "$1: no line \`$2\`"
}
printf 'import pattern as p\nimport control (..)\nevents = length (p.queryArc (p.cat [s "bd", s "sn"]) (p.Span 0 1))\nmain = print (events + 41)\n' >a.fk
funk a.fk >"$tmp/log" 2>&1
check 'funk a.fk' '42'
printf 'import nosuch\nmain = print 1\n' >b.fk
funk b.fk >"$tmp/log" 2>&1
grep -q "looked for .*a prefix/share/funk/lib/nosuch.fk" "$tmp/log" || fail "funk's module directory is not the installed one"
grep -q "$src" "$tmp/log" && fail "funk looks in the source tree"
mkdir mods && printf 'module two where\ntwo = 2\n' >mods/two.fk
printf 'import two as t\nmain = print t.two\n' >c.fk
funk -M mods c.fk >"$tmp/log" 2>&1
check '-M before FILE' 2
printf 'import two as t\nt.two + 1\n' | funk -M mods >"$tmp/log" 2>&1
check '-M and no FILE' 3
printf 'd1 $ s "bd"\nsig = d.sine 440 * 0.5\n:wait 1000\n' >live.txt
CC=/usr/bin/false XDG_CACHE_HOME="$tmp/nocc" funk-live --audio --no-sleep --cycle 2000 --script live.txt >"$tmp/log" 2>&1
# with no C compiler: the graph functions' glue is linked in
check 'funk-live --audio' '.*audio peak [1-9][0-9]*'
grep -q -i error "$tmp/log" && fail 'funk-live --audio'
f="$tmp/a prefix/share/funk/examples/tidal/cycles-01.fk"
funk check "$f" >"$tmp/log" 2>&1 || fail "funk check $f"
echo PASS
