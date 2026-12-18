#!/usr/bin/env bash
# Run after building Swatch, or pass an unpacked Linux package directory.
set -euo pipefail
cd "$(dirname "$0")/.."
package=${1:-$PWD}
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
export HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config"
prefix="$tmp/test installation"
runtime="$prefix/lib/swatch"
registry="$runtime/projects.json"
install_swatch() {
    bash "$package/install.sh" --prefix "$prefix"
}

install_swatch
cmp "$package/build/projects.json" "$registry"
mkdir -p "$XDG_CONFIG_HOME/swatch"
echo '{"custom":"/srv/www/custom"}' > "$tmp/expected"
cp "$tmp/expected" "$registry"
chmod 600 "$registry"
echo '{"other":"/srv/www/other"}' > "$tmp/other"
cp "$tmp/other" "$XDG_CONFIG_HOME/swatch/projects.json"
echo 'old version' > "$runtime/swatch"
install_swatch
cmp "$tmp/expected" "$registry"
test "$(stat -c %a "$registry")" = 600
cmp "$package/build/swatch" "$runtime/swatch"
"$prefix/bin/swatch" --version

rm "$registry"
ln -s "$tmp/absent.json" "$registry"
install_swatch
test "$(readlink "$registry")" = "$tmp/absent.json"
test ! -e "$tmp/absent.json"
rm "$registry"
install_swatch
cmp "$package/build/projects.json" "$registry"
cmp "$tmp/other" "$XDG_CONFIG_HOME/swatch/projects.json"
echo 'Installation and registry preservation OK'
