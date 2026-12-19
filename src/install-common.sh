# Общие пути и список файлов для установщика и сборки пакета.
swatch_marker='Swatch: managed user installation v1'
swatch_files=(
    LICENSE
    swatch swatch-log swatch-settings projects.json swatch.default.json
    dart-sass/sass dart-sass/src/dart dart-sass/src/sass.snapshot
    lib/liblightningcss_c_bindings.so
    autoprefixer/runner.cjs autoprefixer/javascript.cjs autoprefixer/images.cjs
    icons/icon.{svg,png} icons/{swatch-log,swatch-settings}.{svg,png} icons/swatch-s.svg icons/about.svg
    icons/breeze/{16,22}/{application-exit,code-context,configure,dialog-cancel,document-import,document-open,document-properties,document-save,edit-clear-history,edit-copy,edit-delete,edit-select-all,edit-select-none,external-link-symbolic,folder-pictures,folder-new,folder-open,format-indent-more,globe,go-bottom,go-next,help-about,link,list-add,media-playback-playing,media-playback-stopped,paint-none,project-open,view-filter,view-list-text,view-refresh,window-close}.svg
    icons/breeze/22/{data-error,data-information,data-success}.svg
    install.sh install-common.sh swatch.desktop
    doc/help.md doc/help-{0..11}.png
    doc/README.md doc/CHANGELOG.md doc/dart-sass-LICENSE.txt doc/json-c-LICENSE.txt
    doc/libevent-LICENSE.txt doc/lightningcss-NOTICES.txt doc/qrcodegen-LICENSE.txt
    doc/breeze-icons-NOTICE.txt doc/GPL-3.0.txt doc/LGPL-3.0.txt
)
swatch_legacy_files=(
    icons/about.png
    uninstall.sh
    icons/settings/{light,dark}/{code-context,configure,dialog-cancel,document-open,document-properties,document-save,edit-clear-history,edit-copy,edit-delete,edit-select-all,edit-select-none,folder-new,folder-open,format-indent-more,globe,go-bottom,go-next,link,link-ext,list-add,list-remove,paint-none,save,view-filter,view-refresh,window-close}.{svg,png}
    icons/16/{play,stop,globe,log,refresh,configure,exit,help-about,data-help}.svg
    icons/16/{help-about,data-help}.png
    icons/{play,stop,globe,log,refresh,configure,exit,data-information,data-error,data-success,help-about,data-help}.svg
    icons/{help-about,data-help}.png
    icons/swatch.png icons/swatch-s.png icons/swatch.argb icons/swatch-s.argb
    icons/play.png icons/stop.png icons/globe.png icons/log.png icons/ok.png
    icons/refresh.png icons/configure.png icons/application-exit.png icons/application-exit.svg
    icons/data-information.png icons/data-error.png
    browser/{firefox,chrome}/{manifest.json,background.js,open.js}
)
swatch_legacy_dirs=(icons/16 icons/settings/light icons/settings/dark icons/settings browser/firefox browser/chrome browser)
swatch_dirs=(lib dart-sass/src dart-sass autoprefixer icons/breeze/16 icons/breeze/22 icons/breeze "${swatch_legacy_dirs[@]}" icons doc)

swatch_read_modules() {
    local path manifest=$1/autoprefixer/modules.files
    swatch_modules=()
    [[ -e $manifest || -L $manifest ]] || return 0
    [[ -f $manifest && ! -L $manifest ]] || die "Повреждён список модулей Autoprefixer: $manifest"
    while IFS= read -r path; do
        case $path in
            */../*|*/..|*/./*|*/.|*/) die "Недопустимый путь модуля: $path" ;;
            autoprefixer/node_modules/*) swatch_modules+=("$path") ;;
            *) die "Недопустимый путь модуля: $path" ;;
        esac
    done < "$manifest"
    swatch_modules+=(autoprefixer/modules.files)
    if [[ -e $1/autoprefixer/node || -e $1/autoprefixer/Node.js-LICENSE.txt ]]; then
        swatch_modules+=(autoprefixer/node autoprefixer/Node.js-LICENSE.txt)
    fi
}

swatch_remove_modules() {
    local base=$1 path
    swatch_read_modules "$base"
    [[ ${#swatch_modules[@]} -gt 0 ]] || return 0
    for path in "${swatch_modules[@]}"; do
        if [[ ! -d $base/$path || -L $base/$path ]]; then
            rm -f -- "$base/$path"
        fi
    done
    if [[ -d $base/autoprefixer/node_modules ]]; then
        find "$base/autoprefixer/node_modules" -depth -type d -empty -delete
    fi
}

die() {
    printf 'Swatch: %s\n' "$*" >&2
    exit 1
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
    if [[ -d $runtime/autoprefixer/node_modules || -L $runtime/autoprefixer/node_modules ]]; then
        [[ -z $(find "$runtime/autoprefixer/node_modules" -type l -print -quit) ]] ||
            die "В каталоге модулей Autoprefixer обнаружена символическая ссылка."
    fi
}

check_link() {
    local name=$1 target=$2
    [[ ! -e $bin_dir/$name && ! -L $bin_dir/$name ]] && return 0
    [[ -L $bin_dir/$name && $(readlink -- "$bin_dir/$name") == "$runtime/$target" ]] ||
        die "Команда уже установлена другим способом: $bin_dir/$name"
}
