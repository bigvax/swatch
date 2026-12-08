#!/usr/bin/env bash
set -euo pipefail

script=$(realpath -- "$0")
package=${script%/*}
source "$package/src/install-common.sh"
setup_paths "${HOME:+$HOME/.local}" "$@"

package_file() {
    mode=644
    case $1 in
        uninstall.sh) source_file="$package/$1"; mode=755 ;;
        install-common.sh) source_file="$package/src/$1" ;;
        doc/*) source_file="$package/$1" ;;
        swatch|swatch-log|dart-sass/sass|dart-sass/src/dart)
            source_file="$package/build/$1"; mode=755 ;;
        *) source_file="$package/build/$1" ;;
    esac
}

# Проверяем комплект до любых изменений в каталоге назначения.
for path in "${swatch_files[@]}"; do
    package_file "$path"
    [[ -f $source_file && -r $source_file ]] ||
        die "Файл не найден: $source_file. Распакуй архив полностью или выполни make."
done

mkdir -p -- "$lib_dir" "$bin_dir"
exec {lock_fd}<"$lib_dir"
flock -x "$lock_fd"
check_runtime
check_link swatch swatch
check_link swatch-uninstall uninstall.sh

stage=$(mktemp -d -- "$lib_dir/.swatch-stage.XXXXXXXX")
backup=''
linked=()
publish_attempted=false
committed=false

cleanup() {
    local status=$?
    trap - EXIT HUP INT TERM
    if [[ $committed == false ]]; then
        local name
        for name in "${linked[@]}"; do
            target=swatch
            [[ $name != swatch-uninstall ]] || target=uninstall.sh
            if [[ -L $bin_dir/$name && $(readlink -- "$bin_dir/$name") == "$runtime/$target" ]]; then
                rm -f -- "$bin_dir/$name"
            fi
        done
        if [[ $publish_attempted == true && ! -e $stage/runtime ]] &&
            ! mv -T -- "$runtime" "$stage/runtime"; then
            printf 'Не удалось убрать новую установку: %s\n' "$runtime" >&2
            status=1
        fi
        if [[ -n $backup && -d $backup/runtime ]]; then
            if ! mv -T -- "$backup/runtime" "$runtime"; then
                printf 'Резервная копия установки: %s\n' "$backup/runtime" >&2
                backup=''
                status=1
            fi
        fi
    fi
    rm -rf -- "$stage"
    if [[ -n $backup ]]; then
        rm -rf -- "$backup"
    fi
    exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

mkdir -- "$stage/runtime"
if [[ -d $runtime ]]; then
    cp -a -- "$runtime/." "$stage/runtime/"
fi
for path in "${swatch_legacy_icons[@]}"; do
    if [[ ! -d $stage/runtime/$path || -L $stage/runtime/$path ]]; then
        rm -f -- "$stage/runtime/$path"
    fi
done
for path in "${swatch_files[@]}"; do
    package_file "$path"
    # Сначала убираем прежнюю запись, чтобы не писать через ссылку.
    rm -f -- "$stage/runtime/$path"
    install -D -m "$mode" -- "$source_file" "$stage/runtime/$path"
done
printf '%s\n%s\n' "$swatch_marker" "$prefix" > "$stage/runtime/.swatch-install"

if [[ -d $runtime ]]; then
    backup=$(mktemp -d -- "$lib_dir/.swatch-backup.XXXXXXXX")
    mv -T -- "$runtime" "$backup/runtime"
fi
publish_attempted=true
mv -T -- "$stage/runtime" "$runtime"
for name in swatch swatch-uninstall; do
    if [[ ! -L $bin_dir/$name ]]; then
        target=swatch
        [[ $name != swatch-uninstall ]] || target=uninstall.sh
        linked+=("$name")
        ln -s -- "$runtime/$target" "$bin_dir/$name"
    fi
done
committed=true

printf 'Swatch установлен: %s\nУдаление: %s\n' "$bin_dir/swatch" "$bin_dir/swatch-uninstall"
case :${PATH-}: in
    *":$bin_dir:"*) ;;
    *) printf 'Каталог %s отсутствует в PATH. Можно запустить Swatch по полному пути.\n' "$bin_dir" ;;
esac
