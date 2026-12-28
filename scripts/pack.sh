#!/bin/sh
# Pack a build into funk-VERSION-NAME.tar.gz: the installation, the CLAP
# plugin if built, and the licences of what is linked in.
#   pack.sh BUILD NAME
set -e
build=$1 name=$2
version=$("$build/funk" --version | cut -d' ' -f2)
dir=funk-$version-$name
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cmake --install "$build" --prefix "$tmp/$dir" >/dev/null
if [ -d "$build/clap" ]; then
  mkdir "$tmp/$dir/plugin"
  cp -R "$build/clap/." "$tmp/$dir/plugin/"
fi
cp LICENSE README.md "$tmp/$dir/"
for f in thirdparty/*/LICENSE* thirdparty/*/COPYING*; do
  [ -f "$f" ] || continue
  mkdir -p "$tmp/$dir/share/doc/funk/$(basename "$(dirname "$f")")"
  cp "$f" "$tmp/$dir/share/doc/funk/$(basename "$(dirname "$f")")/"
done
tar -czf "$dir.tar.gz" -C "$tmp" "$dir"
echo "$dir.tar.gz"
