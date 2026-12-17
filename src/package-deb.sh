#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname -- "$0")/.."
source src/install-common.sh

package=swatch-site
version=${1:?Укажи версию Debian-пакета}
arch=amd64
maintainer=${DEB_MAINTAINER:-Swatch local builds <swatch@localhost>}
dpkg --validate-version "$version"
[[ $(dpkg --print-architecture) == "$arch" ]] || die "Готовая сборка рассчитана на $arch."

mkdir -p dist
stage=$(mktemp -d dist/.deb.XXXXXXXX)
trap 'rm -rf -- "$stage"' EXIT
tree="$stage/package"
runtime="$tree/usr/lib/$package"
docs="$tree/usr/share/doc/$package"

install -d -m 0755 "$tree/DEBIAN" "$tree/usr/bin" "$runtime" "$docs"
# Common file list for the local installer and the system package.
swatch_read_modules build
[[ ${#swatch_modules[@]} -gt 3 && -x build/autoprefixer/node ]] ||
    die 'Подготовь модули и Node.js командой make linux-autoprefixer-runtime.'
for path in "${swatch_files[@]}" "${swatch_modules[@]}"; do
    case $path in
        install-common.sh|install.sh|swatch.desktop) ;;
        LICENSE|doc/*) install -D -m 0644 "$path" "$docs/${path#doc/}" ;;
        swatch|swatch-log|swatch-settings|dart-sass/sass|dart-sass/src/dart|autoprefixer/node|autoprefixer/node_modules/@esbuild/*/bin/esbuild)
            install -D -m 0755 "build/$path" "$runtime/$path" ;;
        *) install -D -m 0644 "build/$path" "$runtime/$path" ;;
    esac
done
ln -s "../lib/$package/swatch" "$tree/usr/bin/swatch"

install -D -m 0644 src/swatch.desktop "$tree/usr/share/applications/swatch-site.desktop"
install -D -m 0644 build/icons/icon.svg "$tree/usr/share/icons/hicolor/scalable/apps/swatch-site.svg"

size=$(du -sk "$tree/usr" | cut -f1)
# A distro build may link json-c and libevent dynamically.
libraries=$(readelf -d "$runtime/swatch" "$runtime/swatch-settings")
extra_depends=
if [[ "$libraries" == *'[libjson-c.so.5]'* ]]; then
    extra_depends+=', libjson-c5'
fi
if [[ "$libraries" == *'[libevent-2.1.so.7]'* ]]; then
    extra_depends+=', libevent-2.1-7t64'
fi
qt=$(readelf -V "$runtime/swatch-log" "$runtime/swatch-settings" | awk '/Name: Qt_6[.][0-9]+/{sub(/^.*Name: Qt_/,""); print $1}' | sort -V | tail -1)
qt=${qt:-6.8}
cat > "$tree/DEBIAN/control" <<CONTROL
Package: $package
Version: $version
Architecture: $arch
Maintainer: $maintainer
Section: devel
Priority: optional
Installed-Size: $size
Depends: libc6 (>= 2.39), libcurl4t64, libglib2.0-0t64, libqt6core6t64 (>= $qt.0), libqt6gui6 (>= $qt.0), libqt6widgets6 (>= $qt.0), libqt6svg6 (>= $qt.0), libgcc-s1, libstdc++6$extra_depends
Recommends: libnotify-bin, librsvg2-common, xdg-utils
Suggests: qt6-wayland, qt6-svg-plugins
Description: SCSS watcher and live reload proxy
 Watches local Sass projects, compiles CSS and reloads the browser after
 changes. Includes Dart Sass, Lightning CSS, Autoprefixer, a settings editor and a project log viewer.
CONTROL
(
    cd "$tree"
    find usr -type f -print0 | LC_ALL=C sort -z | xargs -0r md5sum > DEBIAN/md5sums
)
chmod 0644 "$tree/DEBIAN/control" "$tree/DEBIAN/md5sums"
filename="${package}_${version}_${arch}.deb"
dpkg-deb --root-owner-group --build "$tree" "$stage/$filename"
mv -f -- "$stage/$filename" "dist/$filename"
printf '%s\n' "dist/$filename"
