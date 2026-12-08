#!/usr/bin/env bash
set -euo pipefail

script=$(realpath -- "$0")
directory=${script%/*}
default_prefix=${HOME:+$HOME/.local}
if [[ -f $directory/.swatch-install ]]; then
    source "$directory/install-common.sh"
    mapfile -t marker < "$directory/.swatch-install"
    [[ ${marker[0]-} == "$swatch_marker" && ${marker[1]-} == /* ]] ||
        die "Повреждён файл установки: $directory/.swatch-install"
    default_prefix=${marker[1]}
else
    source "$directory/src/install-common.sh"
fi
setup_paths "$default_prefix" "$@"

if [[ -d $lib_dir ]]; then
    exec {lock_fd}<"$lib_dir"
    flock -x "$lock_fd"
fi
check_runtime
# Каталоги, созданные пользователем вместо файлов комплекта, сохраняются.
# Удаляем только ссылки, которые ведут на эту установку.
for name in swatch swatch-uninstall; do
    target=swatch
    [[ $name != swatch-uninstall ]] || target=uninstall.sh
    if [[ -L $bin_dir/$name && $(readlink -- "$bin_dir/$name") == "$runtime/$target" ]]; then
        rm -f -- "$bin_dir/$name"
    fi
done

if [[ ! -d $runtime ]]; then
    printf 'Swatch не установлен в %s\n' "$prefix"
    exit 0
fi

for path in "${swatch_files[@]}" "${swatch_legacy_icons[@]}"; do
    if [[ ! -d $runtime/$path || -L $runtime/$path ]]; then
        rm -f -- "$runtime/$path"
    fi
done
for dir in "${swatch_dirs[@]}"; do
    rmdir -- "$runtime/$dir" 2>/dev/null || true
done
if [[ -z $(find "$runtime" -mindepth 1 -maxdepth 1 ! -name .swatch-install -print -quit) ]]; then
    rm -f -- "$runtime/.swatch-install"
    rmdir -- "$runtime"
else
    printf 'Дополнительные файлы сохранены в %s\n' "$runtime"
fi
printf 'Swatch удалён из %s\n' "$prefix"
