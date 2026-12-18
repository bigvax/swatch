#!/usr/bin/env bash
set -euo pipefail

script=$(realpath -- "$0")
directory=${script%/*}
default_prefix=${HOME:+$HOME/.local}
installed=false
if [[ -f $directory/.swatch-install ]]; then
    source "$directory/install-common.sh"
    mapfile -t marker < "$directory/.swatch-install"
    [[ ${marker[0]-} == "$swatch_marker" && ${marker[1]-} == /* ]] ||
        die "Повреждён файл установки: $directory/.swatch-install"
    default_prefix=${marker[1]}
    installed=true
else
    source "$directory/src/install-common.sh"
fi

action=''
prefix_arg=''
while (( $# )); do
    case $1 in
        -i|--install|-r|--remove|-p|--purge)
            [[ -z $action ]] || die 'Укажи одно действие. См. --help.'
            action=$1 ;;
        --prefix)
            [[ -z $prefix_arg && ${2-} == /* ]] ||
                die 'Для --prefix укажи один абсолютный путь.'
            prefix_arg=$2
            shift ;;
        -h|--help)
            printf 'Использование\n  %s [ДЕЙСТВИЕ] [--prefix АБСОЛЮТНЫЙ_ПУТЬ]\n\n' "${0##*/}"
            printf '%s\n' \
                '  -i, --install  Установить или обновить Swatch (действие по умолчанию).' \
                '  -r, --remove   Удалить программу, сохранив настройки и журналы.' \
                '  -p, --purge    Удалить программу, список проектов и локальные журналы.' \
                '  -h, --help     Показать справку.' \
                '' \
                'Конфиги swatch.json в проектах сохраняются при удалении.'
            printf '\nПрефикс по умолчанию: %s\n' "$default_prefix"
            exit 0 ;;
        *) die "Неизвестный аргумент: $1. См. --help." ;;
    esac
    shift
done
selected_prefix=${prefix_arg:-$default_prefix}
[[ $selected_prefix == /* ]] || die 'Не удалось определить префикс. Укажи --prefix.'
prefix=$(realpath -m -- "$selected_prefix")
lib_dir="$prefix/lib"
bin_dir="$prefix/bin"
runtime="$lib_dir/swatch"
menu_dir="$prefix/share/applications"
menu_entry="$menu_dir/swatch-site.desktop"

declare -A commands=([swatch]=swatch [swatch-install]=install.sh)

remove_link() {
    local name=$1 target=$2
    if [[ -L $bin_dir/$name && $(readlink -- "$bin_dir/$name") == "$runtime/$target" ]]; then
        rm -f -- "$bin_dir/$name"
    fi
}

remove_menu() {
    if [[ -L $menu_entry && $(readlink -- "$menu_entry") == "$runtime/swatch.desktop" ]]; then
        rm -f -- "$menu_entry"
    fi
}

remove_installation() {
    if [[ -d $lib_dir ]]; then
        exec {lock_fd}<"$lib_dir"
        flock -x "$lock_fd"
    fi
    check_runtime
    local name path dir
    for name in "${!commands[@]}"; do
        remove_link "$name" "${commands[$name]}"
    done
    remove_link swatch-uninstall uninstall.sh
    remove_menu

    if [[ ! -d $runtime ]]; then
        printf 'Swatch не установлен в %s\n' "$prefix"
        return
    fi
    swatch_remove_modules "$runtime"
    for path in "${swatch_files[@]}" "${swatch_legacy_files[@]}"; do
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
}

purge_data() {
    local config_dir=$1 state_dir=$2 path
    rm -f -- "$config_dir/projects.json"
    for path in "$state_dir"/swatch-*.service.log; do
        if [[ -f $path || -L $path ]]; then
            rm -f -- "$path"
        fi
    done
    rmdir --ignore-fail-on-non-empty -- "$config_dir" "$state_dir" 2>/dev/null || true
    printf 'Пользовательский список проектов и локальные журналы Swatch удалены.\n'
}

case $action in
    -r|--remove)
        remove_installation
        exit ;;
    -p|--purge)
        config_home=${XDG_CONFIG_HOME-}
        state_home=${XDG_STATE_HOME-}
        [[ $config_home == /* ]] || config_home=${HOME:+$HOME/.config}
        [[ $state_home == /* ]] || state_home=${HOME:+$HOME/.local/state}
        [[ $config_home == /* && $state_home == /* ]] ||
            die 'Задай HOME или абсолютные XDG_CONFIG_HOME и XDG_STATE_HOME.'
        remove_installation
        purge_data "$config_home/swatch" "$state_home/swatch"
        exit ;;
esac

[[ $installed == false ]] || die 'Для установки или обновления запусти install.sh из архива.'
package=$directory
swatch_read_modules "$package/build"
package_modules=("${swatch_modules[@]}")

package_file() {
    mode=644
    case $1 in
        install.sh) source_file="$package/$1"; mode=755 ;;
        install-common.sh|swatch.desktop) source_file="$package/src/$1" ;;
        LICENSE|doc/*) source_file="$package/$1" ;;
        swatch|swatch-log|swatch-settings|dart-sass/sass|dart-sass/src/dart|autoprefixer/node|autoprefixer/node_modules/@esbuild/*/bin/esbuild)
            source_file="$package/build/$1"; mode=755 ;;
        *) source_file="$package/build/$1" ;;
    esac
}

# Проверяем комплект до любых изменений в каталоге назначения.
for path in "${swatch_files[@]}" "${package_modules[@]}"; do
    package_file "$path"
    [[ -f $source_file && -r $source_file ]] ||
        die "Файл не найден: $source_file. Распакуй архив полностью или выполни make."
done

mkdir -p -- "$lib_dir" "$bin_dir" "$menu_dir"
exec {lock_fd}<"$lib_dir"
flock -x "$lock_fd"
check_runtime
for name in "${!commands[@]}"; do
    check_link "$name" "${commands[$name]}"
done

if [[ -e $menu_entry || -L $menu_entry ]]; then
    [[ -L $menu_entry && $(readlink -- "$menu_entry") == "$runtime/swatch.desktop" ]] ||
        die "Пункт меню уже установлен другим способом: $menu_entry"
fi

stage=$(mktemp -d -- "$lib_dir/.swatch-stage.XXXXXXXX")
backup=''
linked=()
menu_linked=false
publish_attempted=false
committed=false

cleanup() {
    local status=$?
    trap - EXIT HUP INT TERM
    if [[ $committed == false ]]; then
        local name
        if [[ $menu_linked == true ]]; then remove_menu; fi
        for name in "${linked[@]}"; do
            remove_link "$name" "${commands[$name]}"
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
swatch_remove_modules "$stage/runtime"
for path in "${swatch_legacy_files[@]}"; do
    if [[ ! -d $stage/runtime/$path || -L $stage/runtime/$path ]]; then
        rm -f -- "$stage/runtime/$path"
    fi
done
for dir in "${swatch_legacy_dirs[@]}"; do
    rmdir -- "$stage/runtime/$dir" 2>/dev/null || true
done
for path in "${swatch_files[@]}" "${package_modules[@]}"; do
    # Список из архива нужен только при отсутствии пользовательского списка.
    if [[ $path == projects.json && ( -e $stage/runtime/$path || -L $stage/runtime/$path ) ]]; then
        continue
    fi
    package_file "$path"
    # Сначала убираем прежнюю запись, чтобы не писать через ссылку.
    rm -f -- "$stage/runtime/$path"
    install -D -m "$mode" -- "$source_file" "$stage/runtime/$path"
done
# Exec uses an absolute path, so startup does not depend on the desktop PATH.
desktop_value() {
    local value=$1
    value=${value//\\/\\\\}
    value=${value//$'\n'/\\n}
    value=${value//$'\r'/\\r}
    value=${value//$'\t'/\\t}
    printf '%s' "$value"
}
desktop_exec() {
    local value=$1
    value=${value//%/%%}
    value=${value//\\/\\\\}
    value=${value//\"/\\\"}
    value=${value//\$/\\\$}
    value=${value//\`/\\\`}
    desktop_value "\"$value\""
}
while IFS= read -r line; do
    case $line in
        Exec=*) printf 'Exec=/usr/bin/env %s --projects\n' "$(desktop_exec "$runtime/swatch-settings")" ;;
        Icon=*) printf 'Icon=%s\n' "$(desktop_value "$runtime/icons/icon.svg")" ;;
        *) printf '%s\n' "$line" ;;
    esac
done < "$package/src/swatch.desktop" > "$stage/runtime/swatch.desktop"

printf '%s\n%s\n' "$swatch_marker" "$prefix" > "$stage/runtime/.swatch-install"

if [[ -d $runtime ]]; then
    backup=$(mktemp -d -- "$lib_dir/.swatch-backup.XXXXXXXX")
    mv -T -- "$runtime" "$backup/runtime"
fi
publish_attempted=true
mv -T -- "$stage/runtime" "$runtime"
for name in "${!commands[@]}"; do
    if [[ ! -L $bin_dir/$name ]]; then
        linked+=("$name")
        ln -s -- "$runtime/${commands[$name]}" "$bin_dir/$name"
    fi
done
if [[ ! -L $menu_entry ]]; then
    ln -s -- "$runtime/swatch.desktop" "$menu_entry"
    menu_linked=true
fi
committed=true
remove_link swatch-uninstall uninstall.sh

printf 'Swatch установлен: %s\nУправление установкой: %s\n' "$bin_dir/swatch" "$bin_dir/swatch-install"
case :${PATH-}: in
    *":$bin_dir:"*) ;;
    *) printf 'Каталог %s отсутствует в PATH. Можно запустить Swatch по полному пути.\n' "$bin_dir" ;;
esac

