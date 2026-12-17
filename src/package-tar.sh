#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname -- "$0")/.."
source src/install-common.sh
version=${1:?Укажи версию Swatch}
swatch_read_modules build
[[ ${#swatch_modules[@]} -gt 3 && -x build/autoprefixer/node ]] ||
    die 'Подготовь модули и Node.js командой make linux-autoprefixer-runtime.'
mkdir -p dist
stage=$(mktemp -d dist/.tar.XXXXXXXX)
trap 'rm -rf -- "$stage"' EXIT
tree="$stage/swatch"
mkdir -p "$tree/build"
cp -a -- Makefile Makefile.windows LICENSE README.md install.sh doc src "$tree/"
rm -rf -- "$tree/src/autoprefixer/node_modules"
for path in "${swatch_files[@]}" "${swatch_modules[@]}"; do
    case $path in
        LICENSE|doc/*|install.sh|install-common.sh|swatch.desktop) continue ;;
    esac
    mkdir -p "$tree/build/$(dirname -- "$path")"
    cp -p -- "build/$path" "$tree/build/$path"
done
archive="swatch-$version-linux-x86_64.tar.gz"
tar -czf "$stage/$archive" -C "$stage" swatch
mv -- "$stage/$archive" "dist/$archive"
printf '%s\n' "dist/$archive"
