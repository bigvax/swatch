# Общие пути и список файлов для install.sh и uninstall.sh.
swatch_marker='Swatch: managed user installation v1'
swatch_files=(
    swatch swatch-log projects.json swatch.default.json
    dart-sass/sass dart-sass/src/dart dart-sass/src/sass.snapshot
    lib/liblightningcss_c_bindings.so
    icons/icon.svg icons/swatch-s.svg
    icons/data-information.svg icons/data-error.svg icons/data-success.svg
    icons/play.svg icons/stop.svg icons/globe.svg icons/log.svg
    icons/refresh.svg icons/configure.svg icons/exit.svg
    uninstall.sh install-common.sh
    doc/README.md doc/CHANGELOG.md doc/dart-sass-LICENSE.txt doc/json-c-LICENSE.txt
    doc/libevent-LICENSE.txt doc/lightningcss-NOTICES.txt
    doc/breeze-icons-NOTICE.txt doc/GPL-3.0.txt doc/LGPL-3.0.txt
)
swatch_legacy_icons=(
    icons/swatch.png icons/swatch-s.png icons/swatch.argb icons/swatch-s.argb
    icons/play.png icons/stop.png icons/globe.png icons/log.png icons/ok.png
    icons/refresh.png icons/configure.png icons/application-exit.png icons/application-exit.svg
    icons/data-information.png icons/data-error.png
)
swatch_dirs=(lib dart-sass/src dart-sass icons doc)

die() {
    printf 'Swatch: %s\n' "$*" >&2
    exit 1
}

setup_paths() {
    local default_prefix=$1
    shift
    case "${1-}" in
        -h|--help)
            printf 'Использование\n  %s [--prefix АБСОЛЮТНЫЙ_ПУТЬ]\n\nПрефикс по умолчанию: %s\n' \
                "${0##*/}" "$default_prefix"
            exit 0 ;;
        --prefix)
            [[ $# == 2 && $2 == /* ]] || die 'Для --prefix укажи абсолютный путь.'
            default_prefix=$2 ;;
        '') [[ $# == 0 ]] || die 'См. --help.' ;;
        *) die 'Неизвестный аргумент. См. --help.' ;;
    esac
    [[ $default_prefix == /* ]] || die 'Не удалось определить префикс. Укажи --prefix.'
    prefix=$(realpath -m -- "$default_prefix")
    lib_dir="$prefix/lib"
    bin_dir="$prefix/bin"
    runtime="$lib_dir/swatch"
}

check_runtime() {
    [[ ! -e $runtime && ! -L $runtime ]] && return 0
    [[ -d $runtime && ! -L $runtime && -f $runtime/.swatch-install && ! -L $runtime/.swatch-install ]] &&
        [[ $(< "$runtime/.swatch-install") == "$swatch_marker"$'\n'"$prefix" ]] ||
        die "Каталог не принадлежит этой установке: $runtime"
    local dir
    for dir in "${swatch_dirs[@]}"; do
        [[ ! -L $runtime/$dir ]] || die "В каталоге установки обнаружена символическая ссылка: $runtime/$dir"
    done
}

check_link() {
    local name=$1 target=$2
    [[ ! -e $bin_dir/$name && ! -L $bin_dir/$name ]] && return 0
    [[ -L $bin_dir/$name && $(readlink -- "$bin_dir/$name") == "$runtime/$target" ]] ||
        die "Команда уже установлена другим способом: $bin_dir/$name"
}
