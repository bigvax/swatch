#include "build_tasks.h"
#include "breeze_icons.h"
#include "settings_json.h"
#include "project_log.h"
#include "project_picker.h"
#include "update_schedule.h"
#include "settings_protocol.h"
#include "php_log_watch.h"

extern "C" {
#include "css_format.h"
#include "lightning.h"
#include "live.h"
}

#include <QApplication>
#include <QCommandLineParser>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QIcon>
#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QPushButton>
#include <QVBoxLayout>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QMenu>
#include "tray_menu.h"
#include <QMessageBox>
#include <QProcess>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>
#include <QThread>

using namespace swatch;

namespace {

struct Target {
    QString input;
    QString output;
};

bool under(const QString &path, const QString &directory)
{
    return path.compare(directory, Qt::CaseInsensitive) == 0 ||
        path.startsWith(directory.endsWith('/') ? directory : directory + '/', Qt::CaseInsensitive);
}

struct LiveSettings {
    QByteArray upstream;
    bool staticSite = false;
    std::shared_ptr<GHashTable> routes;
    unsigned port = 0;
    QString root;
    QSet<QString> extensions, outputs;
    QStringList excluded;
    bool lan = false;
    bool afterBuild = false;
    css_mode cssMode = CSS_AUTO;

    bool ignores(const QString &path) const
    {
        for (const auto &directory : excluded)
            if (under(path, directory))
                return true;
        return false;
    }
};

struct Project {
    QString config;
    QString directory;
    QString name, description;
    QString watch;
    LiveSettings scssFilter;
    QString style;
    QString processor;
    QString autoprefixerOptions;
    QByteArray indent;
    unsigned indentWidth = 2;
    bool sourceMap = false;
    bool notifications = false;
    bool scssNotifications = false;
    bool errorNotifications = true;
    QByteArray phpLog;
    LogLimits logLimits;
    bool tray = true;
    QStringList warnings;
    QList<Target> targets;
    QString javascriptEntry;
    LiveSettings live;
    bool builtin = false;
    std::unique_ptr<build_tasks, decltype(&build_tasks_free)> tasks{nullptr, build_tasks_free};
};

QByteArray readFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

bool writeFile(const QString &path, const QByteArray &bytes)
{
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}

QString absolutePath(const QString &parent, const QString &path)
{
    return QDir::cleanPath(QDir(parent).absoluteFilePath(QDir::fromNativeSeparators(path)));
}

bool readLiveSettings(json_object *options, Project &project, QString &error)
{
    if (!options || (json_object_is_type(options, json_type_boolean) && !json_object_get_boolean(options)))
        return true;
    if (!json_object_is_type(options, json_type_object)) {
        error = "liveReload должен быть объектом или false.";
        return false;
    }
    auto &live = project.live;
    auto *port = member(options, "port");
    const auto number = json_object_get_int64(port);
    if (!json_object_is_type(port, json_type_int) || number < 1 || number > 65535) {
        error = "liveReload.port должен быть целым числом от 1 до 65535.";
        return false;
    }
    live.port = unsigned(number);
    json_object *lan = nullptr;
    if (json_object_object_get_ex(options, "lan", &lan) && !json_object_is_type(lan, json_type_boolean)) {
        error = "liveReload.lan должен быть true или false.";
        return false;
    }
    live.lan = json_object_get_boolean(lan);
    if (const char *problem = live_css_mode(options, &live.cssMode)) {
        error = QString::fromUtf8(problem);
        return false;
    }
    GHashTable *routes = nullptr;
    if (const char *problem = live_routes(options, project.directory.toUtf8().constData(), &routes, project.name.toUtf8().constData())) {
        error = QString::fromUtf8(problem);
        return false;
    }
    if (routes) live.routes.reset(routes, g_hash_table_unref);
    live.staticSite = json_object_object_get_ex(options, "staticRoot", nullptr);
    if (live.staticSite) {
        const QString site = stringValue(member(options, "staticRoot"));
        const QFileInfo folder(absolutePath(project.directory, site));
        if (site.isEmpty() || !folder.isDir() || json_object_object_get_ex(options, "proxy", nullptr)) {
            error = "Выбери существующую папку сайта и убери liveReload.proxy.";
            return false;
        }
        live.upstream = folder.canonicalFilePath().toUtf8();
    } else {
        const auto url = sourceSiteUrl(stringValue(member(options, "proxy")), project.name);
        if (url.isEmpty()) {
            error = "Укажи исходный адрес сайта HTTP или HTTPS без параметров запроса.";
            return false;
        }
        if (url.scheme() == "http" && url.port(80) == number &&
            (url.host() == "localhost" || url.host() == "127.0.0.1")) {
            error = "Исходному сайту и Live Reload нужны разные порты.";
            return false;
        }
        live.upstream = url.toEncoded(QUrl::StripTrailingSlash);
    }
    const QString watch = stringValue(member(options, "watch"));
    live.root = QFileInfo(absolutePath(project.directory, watch)).canonicalFilePath();
    if (watch.isEmpty() || !QFileInfo(live.root).isDir()) {
        error = "Папка наблюдения Live Reload не найдена.";
        return false;
    }
    auto *extensions = member(options, "extensions");
    if (!json_object_is_type(extensions, json_type_array) || !json_object_array_length(extensions)) {
        error = "Укажи список расширений Live Reload.";
        return false;
    }
    static const QRegularExpression extension(QStringLiteral(R"(\A\.[A-Za-z0-9]+\z)"));
    for (size_t i = 0; i < json_object_array_length(extensions); i++) {
        const auto suffix = stringValue(json_object_array_get_idx(extensions, i));
        if (!extension.match(suffix).hasMatch()) {
            error = "В Live Reload ожидаются расширения вида .php.";
            return false;
        }
        live.extensions.insert(suffix.mid(1).toLower());
    }
    auto *excluded = member(options, "ignore");
    if (excluded && !json_object_is_type(excluded, json_type_array)) {
        error = "liveReload.ignore должен быть списком путей.";
        return false;
    }
    for (size_t i = 0; excluded && i < json_object_array_length(excluded); i++) {
        const QString path = stringValue(json_object_array_get_idx(excluded, i));
        if (path.isEmpty()) {
            error = "Исключённые пути Live Reload должны быть непустыми.";
            return false;
        }
        live.excluded << absolutePath(project.directory, path);
    }
    for (const auto &target : project.targets) {
        live.outputs.insert(target.output.toCaseFolded());
        if (!live.ignores(target.output) &&
            (live.extensions.contains("scss") || (live.extensions.contains("css") && under(target.output, live.root))))
            live.afterBuild = true;
    }
    return true;
}

QString statePath(const QString &file)
{
    const QString directory = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    return QDir(directory).filePath(file);
}

QString projectKey(const QString &path)
{
    const QByteArray key = (statePath({}) + QChar::Null + path.toCaseFolded()).toUtf8();
    return "swatch-" + QString::fromLatin1(QCryptographicHash::hash(key, QCryptographicHash::Sha256).toHex().left(32));
}

bool runAutoprefixer(const Project &project, QStringList args, QString &diagnostics)
{
    const QString runtime = QCoreApplication::applicationDirPath() + "/autoprefixer/";
    const QString script = runtime + "runner.cjs";
#ifdef Q_OS_WIN
    const QString node = runtime + "node.exe";
#else
    const QString node = "node";
#endif
    QProcess process;
    hideConsoleWindow(process);
    process.setWorkingDirectory(project.directory);
    args.insert(1, project.autoprefixerOptions);
    args.prepend(script);
    process.start(node, args);
    if (!process.waitForFinished(30000)) {
        diagnostics = "Ошибка запуска Autoprefixer или ожидания результата: " + process.errorString();
        return false;
    }
    diagnostics = QString::fromUtf8(process.readAllStandardError()).trimmed();
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}

bool parseProject(const QString &path, const QString &alias, Project &project, QString &error,
                  const QString &projectDirectory = {}, bool checkRuntime = true)
{
    const auto config = parseConfig(readFile(path));
    if (!json_object_is_type(config.get(), json_type_object)) {
        error = "Не удалось прочитать настройки проекта: " + QDir::toNativeSeparators(path);
        return false;
    }
    Project data;
    data.config = path;
    const QString configDirectory = projectDirectory.isEmpty() ? QFileInfo(path).absolutePath() : projectDirectory;
    auto field = [&](const char *key) { return member(config.get(), key); };
    const QString projectRoot = stringValue(field("projectRoot"), ".");
    data.directory = QFileInfo(absolutePath(configDirectory, projectRoot)).canonicalFilePath();
    if ((field("projectRoot") && !json_object_is_type(field("projectRoot"), json_type_string)) ||
        projectRoot.isEmpty() || !QFileInfo(data.directory).isDir()) {
        error = "Основная папка проекта не найдена или недоступна.";
        return false;
    }
    if (field("description") && !json_object_is_type(field("description"), json_type_string)) {
        error = "description должен быть строкой.";
        return false;
    }
    data.name = stringValue(field("name"), alias.isEmpty() ? QString("Swatch") : alias);
    data.description = stringValue(field("description")).simplified();
    data.builtin = field("javascript") || field("images");
    if (field("javascript"))
        data.javascriptEntry = absolutePath(data.directory, stringValue(member(field("javascript"), "entry")));
    const bool imageSettings = json_object_is_type(field("disabledImages"), json_type_object);
    auto *routes = member(field("liveReload"), "staticRoutes");
    json_object *proxyRoutes = member(field("liveReload"), "proxyRoutes");
    const bool staticSite = member(field("liveReload"), "staticRoot") ||
        (json_object_is_type(routes, json_type_object) && json_object_object_length(routes)) ||
        (json_object_is_type(proxyRoutes, json_type_object) && json_object_object_length(proxyRoutes));
    auto *entries = field("targets");
    const Json empty(json_object_new_object(), json_object_put);
    if (!json_object_object_get_ex(config.get(), "targets", nullptr) && (data.builtin || imageSettings || staticSite))
        entries = empty.get();
    if (!json_object_is_type(entries, json_type_object) ||
        (!json_object_object_length(entries) && !data.builtin && !imageSettings && !staticSite)) {
        error = "Настрой сборку SCSS, JavaScript, изображения или встроенный HTTP-сервер.";
        return false;
    }
    if (field("watch") && !json_object_is_type(field("watch"), json_type_string)) {
        error = "watch должен содержать путь к дополнительной папке SCSS.";
        return false;
    }
    const QString watch = stringValue(field("watch"));
    if (!watch.isEmpty() && json_object_object_length(entries)) {
        data.watch = QFileInfo(absolutePath(data.directory, watch)).canonicalFilePath();
        if (data.watch.isEmpty() || !QFileInfo(data.watch).isDir()) {
            error = "Папка SCSS из поля watch не найдена.";
            return false;
        }
    }
    json_object *excluded = nullptr;
    if (json_object_object_get_ex(config.get(), "scssExclude", &excluded)) {
        if (!json_object_is_type(excluded, json_type_array)) {
            error = "scssExclude должен быть списком папок.";
            return false;
        }
        for (size_t i = 0; i < json_object_array_length(excluded); ++i) {
            const QString input = stringValue(json_object_array_get_idx(excluded, i));
            if (input.isEmpty() || input.contains(QChar::Null)) {
                error = "scssExclude должен содержать непустые пути к папкам.";
                return false;
            }
            const QString folder = absolutePath(data.directory, input);
            data.scssFilter.excluded.append(folder);
            const QString canonical = QFileInfo(folder).canonicalFilePath();
            if (!canonical.isEmpty())
                data.scssFilter.excluded.append(canonical);
        }
    }
    QSet<QString> outputs;
    json_object_object_foreach(entries, input, output) {
        const auto scss = QString::fromUtf8(input);
        const QString css = stringValue(output);
        if (!scss.endsWith(".scss", Qt::CaseInsensitive) || !css.endsWith(".css", Qt::CaseInsensitive)) {
            error = "В файлах сборки ожидаются пути .scss → .css.";
            return false;
        }
        Target target{absolutePath(data.directory, scss), absolutePath(data.directory, css)};
        if (outputs.contains(target.output.toCaseFolded())) {
            error = "Выходной файл CSS указан несколько раз: " + css;
            return false;
        }
        outputs.insert(target.output.toCaseFolded());
        data.targets.append(target);
    }

    data.style = stringValue(field("style"), "expanded");
    if (data.style != "expanded" && data.style != "compressed") {
        error = "Допустимые форматы CSS — expanded и compressed.";
        return false;
    }
    auto *selected = field("cssProcessor");
    data.processor = cssProcessor(config.get());
    if ((selected && !json_object_is_type(selected, json_type_string)) ||
        (data.processor != "none" && data.processor != "lightning" && data.processor != "autoprefixer")) {
        error = "cssProcessor должен быть none, lightning или autoprefixer.";
        return false;
    }
    if (data.processor == "lightning") {
        auto *options = field("lightningCss");
        const Json defaults(json_object_new_boolean(true), json_object_put);
        if (!options || (json_object_is_type(options, json_type_boolean) && !json_object_get_boolean(options)))
            options = defaults.get();
        if (!lightning_configure(options)) {
            error = "Проверь настройки Lightning CSS.";
            return false;
        }
    } else if (data.processor == "autoprefixer") {
        data.autoprefixerOptions = QString::fromUtf8(json_object_to_json_string_ext(field("autoprefixer"),
                                                                                   JSON_C_TO_STRING_PLAIN));
        if (checkRuntime && !runAutoprefixer(data, {"check"}, error)) {
            if (error.isEmpty())
                error = "Не удалось проверить настройки Autoprefixer.";
            return false;
        }
    }
    const QString indent = stringValue(field("cssIndent"), "native");
    if (indent != "native" && indent != "spaces" && indent != "tabs") {
        error = "Допустимые отступы CSS — native, spaces и tabs.";
        return false;
    }
    data.indent = indent.toLatin1();
    const bool tabs = indent == "tabs";
    auto *width = field(tabs ? "cssIndentTabs" : "cssIndentWidth");
    const int64_t number = width ? json_object_get_int64(width) : (tabs ? 1 : 2);
    if ((width && !json_object_is_type(width, json_type_int)) || number < 1 || number > 8) {
        error = "Размер отступа CSS должен быть целым числом от 1 до 8.";
        return false;
    }
    data.indentWidth = unsigned(number);
    data.sourceMap = json_object_get_boolean(field("sourceMap"));
    data.notifications = json_object_get_boolean(field("notifications"));
    data.scssNotifications = data.notifications;
    if (auto *option = field("scssNotifications")) {
        if (!json_object_is_type(option, json_type_boolean)) {
            error = "scssNotifications должен быть true или false.";
            return false;
        }
        data.scssNotifications = json_object_get_boolean(option);
    }
    if (auto *option = field("errorNotifications")) {
        if (!json_object_is_type(option, json_type_boolean)) {
            error = "errorNotifications должен быть true или false.";
            return false;
        }
        data.errorNotifications = json_object_get_boolean(option);
    }
    data.logLimits = LogLimits::from(config.get());
    const QString phpLog = stringValue(field("phpErrorLog"));
    if (!phpLog.isEmpty())
        data.phpLog = absolutePath(data.directory, phpLog).toUtf8();
    auto *tray = field("tray");
    data.tray = !tray || json_object_get_boolean(tray);
    if (auto *warnings = field("silenceDeprecations")) {
        if (!json_object_is_type(warnings, json_type_array)) {
            error = "silenceDeprecations должен быть списком строк.";
            return false;
        }
        for (size_t i = 0; i < json_object_array_length(warnings); i++) {
            auto *warning = json_object_array_get_idx(warnings, i);
            if (!json_object_is_type(warning, json_type_string)) {
                error = "silenceDeprecations должен быть списком строк.";
                return false;
            }
            data.warnings << stringValue(warning);
        }
    }
    if (checkRuntime && !readLiveSettings(field("liveReload"), data, error))
        return false;
    char *taskError = nullptr;
    const QByteArray runtime = (QCoreApplication::applicationDirPath() + "/autoprefixer").toUtf8();
    data.tasks.reset(build_tasks_read(config.get(), data.directory.toUtf8().constData(),
                                     data.config.toUtf8().constData(), runtime.constData(), &taskError));
    const std::unique_ptr<char, decltype(&g_free)> diagnostic(taskError, g_free);
    if (!data.tasks) {
        error = QString::fromUtf8(diagnostic.get());
        return false;
    }
    project = std::move(data);
    return true;
}

void out(const QString &message, FILE *stream = stdout)
{
#ifdef Q_OS_WIN
    DWORD mode = 0, written = 0;
    const HANDLE console = GetStdHandle(stream == stderr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
    if (GetConsoleMode(console, &mode)) {
        const QString line = message + "\r\n";
        if (WriteConsoleW(console, line.utf16(), DWORD(line.size()), &written, nullptr))
            return;
    }
#endif
    QTextStream text(stream);
    text << message << Qt::endl;
}

QString compilerPath()
{
    const QString configured = qEnvironmentVariable("SWATCH_SASS");
    if (!configured.isEmpty())
        return QFileInfo(configured).absoluteFilePath();
    return QCoreApplication::applicationDirPath() + "/dart-sass/src/"
#ifdef Q_OS_WIN
        "dart.exe";
#else
        "dart";
#endif
}

// A Windows reader can briefly deny replacement of the destination. Keep
// publishing atomically and retry only the final rename, never the Sass build.
bool publishOutput(const QString &path, const QByteArray &bytes)
{
    for (int attempt = 0; ; ++attempt) {
        QSaveFile file(path);
        if (file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit())
            return true;
        if (file.error() != QFileDevice::RenameError || attempt == 10) {
            out("Не удалось сохранить " + QDir::toNativeSeparators(path) + ": " + file.errorString(), stderr);
            return false;
        }
        if (attempt == 0)
            out("Повторная попытка замены " + QDir::toNativeSeparators(path) + ": " + file.errorString(), stderr);
        QThread::msleep(100);
    }
}

bool publishTarget(const Target &target, const Project &project)
{
    const QString folder = QFileInfo(target.output).absolutePath();
    if (!QDir().mkpath(folder))
        return false;
    QTemporaryDir staging(QDir(folder).filePath(".swatch-win-XXXXXX"));
    if (!staging.isValid())
        return false;
    const QString staged = staging.filePath(QFileInfo(target.output).fileName());
    QProcess sass;
    hideConsoleWindow(sass);
    QStringList args;
    if (qEnvironmentVariableIsEmpty("SWATCH_SASS"))
        args << QCoreApplication::applicationDirPath() + "/dart-sass/src/sass.snapshot";
    args << "--no-error-css" << ("--style=" + project.style)
         << (project.sourceMap ? "--source-map" : "--no-source-map");
    for (const auto &warning : project.warnings)
        args << "--silence-deprecation=" + warning;
    args << "--" << target.input << staged;
    sass.setWorkingDirectory(project.directory);
    sass.start(compilerPath(), args);
    if (!sass.waitForFinished(120000)) {
        out("Не удалось запустить Dart Sass или истекло время ожидания: " + sass.errorString(), stderr);
        return false;
    }
    const QByteArray diagnostics = sass.readAllStandardError();
    if (!diagnostics.isEmpty())
        out(QString::fromUtf8(diagnostics).trimmed(), stderr);
    if (sass.exitStatus() != QProcess::NormalExit || sass.exitCode() != 0)
        return false;

    const QString stagedMap = staged + ".map";
    const bool processed = project.processor == "lightning";
    if (processed) {
        const auto cssPath = staged.toUtf8();
        const auto mapPath = stagedMap.toUtf8();
        if (!lightning_transform(cssPath.constData(), project.sourceMap ? mapPath.constData() : nullptr,
                                 project.style == "compressed"))
            return false;
    } else if (project.processor == "autoprefixer") {
        QStringList args{"transform", staged};
        if (project.sourceMap)
            args << stagedMap;
        QString diagnostics;
        const bool ok = runAutoprefixer(project, args, diagnostics);
        if (!diagnostics.isEmpty())
            out(diagnostics, stderr);
        if (!ok)
            return false;
    }
    auto map = project.sourceMap ? parseConfig(readFile(stagedMap)) : Json(nullptr, json_object_put);
    auto *sources = member(map.get(), "sources");
    if (project.sourceMap && !json_object_is_type(sources, json_type_array))
        return false;
    if (project.style != "compressed" &&
        !css_format(staged.toUtf8().constData(), map.get(), project.indent.constData(), project.indentWidth))
        return false;
    if (project.sourceMap) {
        if (processed)
            json_object_object_del(map.get(), "sourcesContent");
        for (size_t i = 0; i < json_object_array_length(sources); i++) {
            const auto source = stringValue(json_object_array_get_idx(sources, i));
            if (source.startsWith("../"))
                json_object_array_put_idx(sources, i, json_object_new_string(source.mid(3).toUtf8().constData()));
        }
        if (!publishOutput(target.output + ".map", json_object_to_json_string_ext(map.get(), JSON_C_TO_STRING_PLAIN)))
            return false;
    }
    const QByteArray css = readFile(staged);
    return !css.isNull() && publishOutput(target.output, css);
}

int buildProject(const Project &project)
{
    if (project.processor == "lightning")
        out("Lightning CSS включён.");
    else if (project.processor == "autoprefixer")
        out("Autoprefixer включён.");
    bool ok = true;
    for (const Target &target : project.targets) {
        if (publishTarget(target, project))
            out("CSS обновлён: " + QDir::toNativeSeparators(target.output));
        else {
            out("Ошибка сборки: " + QDir::toNativeSeparators(target.input), stderr);
            ok = false;
        }
    }
    return ok ? 0 : 1;
}

QString registryPath()
{
    return statePath("projects.json");
}

Json registry()
{
    if (QFileInfo::exists(registryPath()))
        return parseConfig(readFile(registryPath()));
    return Json(json_object_new_object(), json_object_put);
}

QString configFor(const QString &alias)
{
    const auto entries = registry();
    const QString directory = stringValue(member(entries.get(), alias.toUtf8().constData()));
    return directory.isEmpty() ? QString() : QDir(directory).filePath("swatch.json");
}

bool initProject(const QString &alias, const QString &directory, const QString &candidate, QString &error,
                 bool useExisting = false, const QByteArray &replaceDigest = {})
{
    if (alias.trimmed().isEmpty() || !QFileInfo(directory).isDir()) {
        error = "Укажи имя проекта и существующий каталог.";
        return false;
    }
    const QString config = QDir(directory).filePath("swatch.json");
    QByteArray bytes;
    if (useExisting) {
        Project validated;
        if (!parseProject(config, alias, validated, error))
            return false;
    } else if (!candidate.isEmpty()) {
        Project validated;
        if (QFileInfo(candidate).canonicalPath().compare(directory, Qt::CaseInsensitive) != 0
            || !parseProject(candidate, alias, validated, error)) {
            if (error.isEmpty())
                error = "Файл настроек должен находиться в каталоге проекта.";
            return false;
        }
        bytes = readFile(candidate);
        if (bytes.isNull()) {
            error = "Не удалось прочитать новый файл настроек.";
            return false;
        }
    } else {
        const auto defaults = parseConfig(readFile(QCoreApplication::applicationDirPath() + "/swatch.default.json"));
        if (!defaults) {
            error = "Шаблон настроек недоступен.";
            return false;
        }
        json_object_object_add(defaults.get(), "name", json_object_new_string(alias.toUtf8().constData()));
        bytes = json_object_to_json_string_ext(defaults.get(), JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE);
        bytes.append('\n');
    }
    if (!QDir().mkpath(QFileInfo(registryPath()).absolutePath())) {
        error = "Не удалось создать папку для списка проектов.";
        return false;
    }
    QLockFile lock(registryPath() + ".lock");
    if (!lock.tryLock()) {
        error = "Список проектов используется в другом окне.";
        return false;
    }
    const auto entries = registry();
    if (!json_object_is_type(entries.get(), json_type_object)) {
        error = "Не удалось прочитать список проектов.";
        return false;
    }
    const QByteArray key = alias.toUtf8();
    if (auto *previous = member(entries.get(), key.constData());
        previous && stringValue(previous).compare(directory, Qt::CaseInsensitive) != 0) {
        error = "Это имя проекта уже используется.";
        return false;
    }
    const QString lockPath = settingsLockPath(config);
    QLockFile configLock(lockPath);
    if (lockPath.isEmpty() || !configLock.tryLock()) {
        error = "Файл настроек используется в другом окне.";
        return false;
    }
    const QFileInfo existing(config);
    if (existing.isSymLink()) {
        error = "Вместо swatch.json найдена символическая ссылка.";
        return false;
    }
    QByteArray original;
    QString backup;
    if (!replaceDigest.isEmpty()) {
        original = readFile(config);
        if (original.isNull() || QCryptographicHash::hash(original, QCryptographicHash::Sha256).toHex() != replaceDigest) {
            error = "Файл swatch.json изменился. Открой мастер заново.";
            return false;
        }
        backup = config + ".bak";
        for (int suffix = 1; QFileInfo::exists(backup) || QFileInfo(backup).isSymLink(); suffix++)
            backup = config + ".bak." + QString::number(suffix);
        if (!QFile::copy(config, backup)) {
            error = "Не удалось сохранить копию старого swatch.json.";
            return false;
        }
        if (readFile(backup) != original || readFile(config) != original || !writeFile(config, bytes)) {
            error = "Не удалось заменить swatch.json. Копия сохранена в " + QDir::toNativeSeparators(backup);
            return false;
        }
    } else if (!useExisting) {
        QFile file(config);
        if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            error = existing.exists() ? "В этом каталоге уже есть swatch.json." : file.errorString();
            return false;
        }
        const bool saved = file.write(bytes) == bytes.size() && file.flush();
        file.close();
        if (!saved) {
            QFile::remove(config);
            error = "Не удалось записать новый swatch.json.";
            return false;
        }
    } else if (!existing.isFile()) {
        error = "Существующий swatch.json больше недоступен.";
        return false;
    }

    const QByteArray value = directory.toUtf8();
    json_object_object_add(entries.get(), key.constData(), json_object_new_string(value.constData()));
    if (writeFile(registryPath(), json_object_to_json_string_ext(entries.get(), JSON_C_TO_STRING_PRETTY))) {
        if (!backup.isEmpty())
            out("Копия старых настроек: " + QDir::toNativeSeparators(backup));
        return true;
    }

    error = "Не удалось записать список проектов.";
    if (!useExisting && readFile(config) == bytes) {
        if (backup.isEmpty())
            QFile::remove(config);
        else if (!writeFile(config, original))
            error += " Старые настройки сохранены в " + QDir::toNativeSeparators(backup);
    }
    return false;
}

QString chooseProject()
{
    for (;;) {
        QDialog dialog;
        dialog.setWindowTitle("Swatch");
        dialog.setWindowIcon(QIcon(QCoreApplication::applicationDirPath() + "/icons/icon.svg"));
        dialog.resize(640, 320);
        auto *layout = new QVBoxLayout(&dialog);
        layout->addWidget(new QLabel("Проекты Swatch"));
        auto *projects = new QTreeWidget;
        layout->addWidget(projects, 1);
        bool showEmpty;
        const auto entries = projectSamples(&showEmpty);
        populateProjectPicker(projects, entries, !showEmpty);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
        buttons->button(QDialogButtonBox::Cancel)->setText("Закрыть");
        auto *start = buttons->addButton("Запустить", QDialogButtonBox::AcceptRole);
        start->setIcon(breezeIcon("media-playback-playing"));
        auto *create = buttons->addButton("Новый проект…", QDialogButtonBox::ActionRole);
        create->setIcon(breezeIcon("folder-new"));
        layout->addWidget(buttons);
        auto update = [=] { start->setEnabled(projects->currentItem() != nullptr); };
        QObject::connect(projects, &QTreeWidget::currentItemChanged, &dialog, update);
        QObject::connect(projects, &QTreeWidget::itemDoubleClicked, start, &QPushButton::click);
        QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        bool creating = false;
        QObject::connect(create, &QPushButton::clicked, &dialog, [&] {
            creating = true;
            dialog.accept();
        });
        if (!projects->topLevelItemCount())
            layout->insertWidget(1, new QLabel("Нет зарегистрированных проектов. Создай новый проект."));
        update();
        if (dialog.exec() != QDialog::Accepted)
            return {};
        if (creating) {
            QProcess::execute(applicationFile("swatch-settings"), {"--new-project"});
            continue;
        }
        auto *item = projects->currentItem();
        return item ? item->data(0, ProjectAliasRole).toString() : QString();
    }
}

void writeProjectLog(const QString &path, const QString &message, const LogLimits &limits)
{
    const auto now = QDateTime::currentDateTime();
    const QByteArray prefix = now.toOffsetFromUtc(now.offsetFromUtc()).toString(Qt::ISODate).toLatin1() + '\t';
    QByteArray entries;
    for (const auto &line : message.split('\n')) {
        if (!line.isEmpty())
            entries += prefix + line.toUtf8() + '\n';
    }
    if (!appendLog(path, entries, limits))
        out("Не удалось записать журнал проекта.", stderr);
    if (!message.trimmed().isEmpty())
        out(message.trimmed());
}

class Watcher : public QObject
{
public:
    struct Selection {
        Project project;
        QString alias, key;
        std::unique_ptr<QLockFile> lock;
    };
    Selection next;

    Watcher(Project project, const QString &alias, const QString &key)
        : project(std::move(project)), alias(alias), key(key)
    {
        hideConsoleWindow(worker);
        notificationTimer.setSingleShot(true);
        connect(&notificationTimer, &QTimer::timeout, this, [this] { updateTray(); });
        diagnosticsTimer.setInterval(400);
        connect(&diagnosticsTimer, &QTimer::timeout, this, [this] { pollDiagnostics(); });
        connect(&editor, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart)
                reportError("Не удалось открыть настройки: " + editor.errorString());
        });
        timer.setSingleShot(true);
        timer.setInterval(200);
        connect(&timer, &QTimer::timeout, this, [this] { build(); });
        scanTimer.setSingleShot(true);
        scanTimer.setInterval(40);
        connect(&scanTimer, &QTimer::timeout, this, [this] { checkChanges(worker.state() != QProcess::NotRunning); });
        const auto scheduleScan = [this] { if (!scanTimer.isActive()) scanTimer.start(); };
        connect(&files, &QFileSystemWatcher::directoryChanged, this, scheduleScan);
        connect(&files, &QFileSystemWatcher::fileChanged, this, [this, scheduleScan](const QString &path) {
            scheduleScan();
            if (running) {
                build_tasks_changed(this->project.tasks.get(), path.toUtf8().constData(), FALSE);
                if (build_tasks_pending(this->project.tasks.get()) && !taskTimer.isActive())
                    taskTimer.start();
            }
        });
        taskTimer.setInterval(40);
        connect(&taskTimer, &QTimer::timeout, this, [this] {
            build_tasks_tick(this->project.tasks.get(), taskLog, this);
            if (!build_tasks_pending(this->project.tasks.get()))
                taskTimer.stop();
        });
        pageTimer.setSingleShot(true);
        pageTimer.setInterval(200);
        connect(&pageTimer, &QTimer::timeout, this, [this] {
            if (scanTimer.isActive()) {
                scanTimer.stop();
                checkChanges(worker.state() != QProcess::NotRunning);
            }
            if (!pageTimer.isActive() && !waitingForBuild())
                refreshPage(RELOAD_PAGE);
        });
        connect(&worker, &QProcess::readyReadStandardOutput, this, [this] { log(QString::fromUtf8(worker.readAllStandardOutput())); });
        connect(&worker, &QProcess::readyReadStandardError, this, [this] { logBuildDiagnostics(); });
        connect(&worker, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
            const bool success = code == 0 && status == QProcess::NormalExit;
            logBuildDiagnostics(true);
            const bool changed = !buildChanges.isEmpty();
            logFileChanges(buildChanges, !success ? "Error" : buildWarnings ? "Warning" : "Ok", "Сборка SCSS");
            if (running && (!success || changed))
                notify(success ? "CSS обновлён" : "Ошибка сборки SCSS. Подробности в журнале.",
                       success ? Notice::Scss : Notice::Error);
            if (!running)
                return;
            checkChanges(true);
            if (pending) {
                pending = false;
                timer.start();
            }
            if (preview && this->project.live.afterBuild && success && !timer.isActive()) {
                refreshPage(pagePending ? RELOAD_PAGE : RELOAD_CSS);
            } else if (pagePending && !waitingForBuild() && !pageTimer.isActive()) {
                pageTimer.start();
            }
        });
        connect(&worker, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) {
                reportError("Не удалось запустить сборку: " + worker.errorString());
                logFileChanges(buildChanges, "Error", "Сборка SCSS");
                if (pending || !scssChanges.isEmpty()) {
                    pending = false;
                    timer.start();
                }
                if (pagePending)
                    pageTimer.start();
            }
        });
        menu.setToolTipsVisible(true);
        menu.addAction(swatch::breezeIcon("project-open"), "Выбор проекта", this, [this] {
            if (editor.state() != QProcess::NotRunning) {
                QMessageBox::information(nullptr, "Выбор проекта", "Сначала закрой настройки текущего проекта.");
                return;
            }
            const auto selected = pickTrayProject(this->project.config);
            if (selected.isEmpty()) return;
            const auto path = QFileInfo(configFor(selected)).canonicalFilePath();
            const auto newKey = projectKey(path);
            if (newKey == this->key) return;
            auto lock = std::make_unique<QLockFile>(statePath(newKey + ".lock"));
            lock->setStaleLockTime(0);
            if (!lock->tryLock()) {
                QMessageBox::warning(nullptr, "Выбор проекта", "Проект уже запущен или занят другим процессом.");
                return;
            }
            Project target;
            QString error;
            if (!parseProject(path, selected, target, error)) {
                reportError(error);
                return;
            }
            next = {std::move(target), selected, newKey, std::move(lock)};
            QCoreApplication::quit();
        });
        menu.addSeparator();
        toggle = menu.addAction("Приостановить наблюдение", this, [this] {
            if (running)
                pause();
            else
                resume();
        });
        menu.addAction(swatch::breezeIcon("view-refresh"), "Перезапустить", this, [this] { reload(); });
        browser = menu.addAction(swatch::breezeIcon("globe"), "Открыть сайт", this, [this] {
            QDesktopServices::openUrl(QUrl(browserAddress()));
        });
        browser->setVisible(false);
        menu.addAction(swatch::breezeIcon("configure"), "Настройки", this, [this] { settings(); });
        menu.addAction(swatch::breezeIcon("view-list-text"), "Журнал проекта", this, [this] {
            if (!QProcess::startDetached(applicationFile("swatch-log"),
                    {"--project", this->project.name, "--file", logPath(), "--config", this->project.config, "--managed-file"}))
                reportError("Не удалось открыть журнал проекта.");
        });
        menu.addAction(swatch::breezeIcon("help-about"), "О программе", this, [this] {
            if (!QProcess::startDetached(applicationFile("swatch-settings"), {"--about"}))
                reportError("Не удалось открыть справку Swatch.");
        });
        menu.addSeparator();
        menu.addAction(swatch::breezeIcon("application-exit"), "Выход", qApp, &QApplication::quit);
        tray.setContextMenu(&menu);
        connect(&tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
            if (reason == QSystemTrayIcon::DoubleClick)
                settings();
        });
        connect(&editor, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
            if (status == QProcess::NormalExit && code == SWATCH_SETTINGS_APPLY)
                reload();
        });
        server.setSocketOptions(QLocalServer::UserAccessOption);
        connect(&server, &QLocalServer::newConnection, this, [this] {
            while (auto *socket = server.nextPendingConnection()) {
                connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
                const auto handle = [this, socket] {
                    if (!socket->canReadLine())
                        return;
                    const QByteArray command = socket->readLine().trimmed();
                    if (command == "reload")
                        reload();
                    if (command == "settings")
                        settings();
                    socket->write("ok\n");
                    socket->flush();
                    if (command == "stop")
                        QTimer::singleShot(0, qApp, &QApplication::quit);
                    socket->disconnectFromServer();
                };
                connect(socket, &QLocalSocket::readyRead, socket, handle);
                handle();
            }
        });
    }

    bool start()
    {
        if (!server.listen(key))
            return false;
        php_log_watch_start(&phpWatch, project.phpLog.constData());
        diagnosticsTimer.start();
        if (project.tray && QFileInfo(updatePreference()).isFile())
            QProcess::startDetached(applicationFile("swatch-settings"), {"--auto-update-check"});
        resume();
        return true;
    }

    ~Watcher()
    {
        running = false;
        build_tasks_stop(project.tasks.get());
        live_stop(preview);
        if (worker.state() != QProcess::NotRunning) {
            worker.kill();
            worker.waitForFinished();
        }
        if (editor.state() != QProcess::NotRunning) {
            editor.terminate();
            if (!editor.waitForFinished(1000)) {
                editor.kill();
                editor.waitForFinished();
            }
        }
    }

private:
    QString logPath() const { return statePath(key + ".log"); }

    enum class Notice { Files, Scss, Error };

    void notify(const QString &message, Notice kind)
    {
        const bool error = kind == Notice::Error;
        const bool enabled = error ? project.errorNotifications :
                             kind == Notice::Scss ? project.scssNotifications : project.notifications;
        if (!enabled || !QSystemTrayIcon::isSystemTrayAvailable())
            return;
        if (!project.tray) {
            notificationTimer.start(10000);
            updateTray();
        }
        tray.showMessage("Swatch — " + project.name, message,
                         error ? QSystemTrayIcon::Critical : QSystemTrayIcon::Information, 8000);
    }

    void reportError(const QString &message, bool showNotification = true)
    {
        log("Error: " + message);
        if (showNotification)
            notify(message, Notice::Error);
    }

    void pollDiagnostics()
    {
        if (!running)
            return;
        char latest[2048];
        const unsigned count = php_log_watch_poll(&phpWatch, project.phpLog.constData(), latest, sizeof latest);
        if (count) {
            const QString message = count == 1 ? "Ошибка PHP / веб-сервера\n" + QString::fromUtf8(latest).left(250) :
                QString("Ошибок PHP / веб-сервера: %1. Подробности в журнале.").arg(count);
            notify(message, Notice::Error);
        }
        if (char *error = live_take_error(preview)) {
            reportError("Live Reload: " + QString::fromUtf8(error), count == 0);
            g_free(error);
        }
    }

    QString browserAddress() const
    {
        return QStringLiteral("http://localhost:%1").arg(project.live.port);
    }

    void startPreview()
    {
        if (preview || project.live.upstream.isEmpty())
            return;
        preview = live_start(project.live.upstream.constData(), project.live.port, project.live.lan, project.live.staticSite, project.live.routes.get());
        if (preview) {
            log("Live Reload: " + browserAddress() + " → " + QString::fromUtf8(project.live.upstream));
            if (project.live.lan && !live_lan_available(preview))
                reportError("LAN-предпросмотр недоступен. Проверь локальный IPv4-адрес и порт.");
        } else {
            const QString message = "Ошибка запуска Live Reload на " + browserAddress() +
                                    ". Проверь, свободен ли порт. Сборка SCSS продолжается.";
            reportError(message);
        }
    }

    void stopPreview()
    {
        live_stop(preview);
        preview = nullptr;
    }

    bool waitingForBuild() const
    {
        return project.live.afterBuild && (timer.isActive() || worker.state() != QProcess::NotRunning);
    }

    void refreshPage(enum reload_kind kind)
    {
        if (!preview || (kind == RELOAD_PAGE && !pagePending))
            return;
        if (kind == RELOAD_CSS) {
            kind = live_css_event(project.live.cssMode, true);
        } else if (!pageChanges.isEmpty()) {
            kind = live_css_event(project.live.cssMode, false);
            for (const auto &file : pageChanges) {
                if (!file.endsWith(".css", Qt::CaseInsensitive)) {
                    kind = RELOAD_PAGE;
                    break;
                }
            }
        }
        pagePending = false;
        pageTimer.stop();
        if (!pageChanges.isEmpty())
            notify(kind == RELOAD_CSS ? "Live Reload обновил стили." : "Live Reload обновил страницу.", Notice::Files);
        logFileChanges(pageChanges, "Ok", "Live Reload");
        live_notify(preview, kind);
        log(kind == RELOAD_CSS ? "Live Reload: обновление стилей."
                                : "Live Reload: обновление страницы после изменения файлов.");
    }

    void log(const QString &message)
    {
        writeProjectLog(logPath(), message, project.logLimits);
    }

    static void taskLog(const char *message, void *data)
    {
        static_cast<Watcher *>(data)->log(QString::fromUtf8(message));
    }

    void logBuildDiagnostics(bool finished = false)
    {
        buildDiagnostics += worker.readAllStandardError();
        if (buildDiagnostics.isEmpty())
            return;
        buildWarnings = true;
        const qsizetype complete = finished ? buildDiagnostics.size() : buildDiagnostics.lastIndexOf('\n') + 1;
        if (complete > 0) {
            log(QString::fromUtf8(buildDiagnostics.first(complete)));
            buildDiagnostics.remove(0, complete);
        }
    }

    void logFileChanges(QSet<QString> &changes, const QString &status, const QString &operation)
    {
        auto paths = changes.values();
        paths.sort(Qt::CaseInsensitive);
        for (const auto &path : paths)
            log(status + ": " + operation + " — " + QDir::toNativeSeparators(path));
        changes.clear();
    }

    void syncPaths(const QStringList &previous, const QSet<QString> &desired)
    {
        QStringList stale, added;
        const QSet<QString> current(previous.begin(), previous.end());
        for (const auto &path : previous)
            if (!desired.contains(path))
                stale << path;
        for (const auto &path : desired)
            if (!current.contains(path))
                added << path;
        if (!stale.isEmpty())
            files.removePaths(stale);
        if (!added.isEmpty()) {
            const auto failed = files.addPaths(added);
            if (!failed.isEmpty())
                reportError("Часть путей недоступна для наблюдения: " + failed.join(", "));
        }
    }

    using Snapshot = QHash<QString, QPair<qint64, QDateTime>>;

    static bool collectChanges(const Snapshot &previous, const Snapshot &current, QSet<QString> &changes)
    {
        bool changed = false;
        for (auto i = current.cbegin(); i != current.cend(); ++i) {
            const auto old = previous.constFind(i.key());
            if (old == previous.cend() || old.value() != i.value()) {
                changes.insert(i.key());
                changed = true;
            }
        }
        for (auto i = previous.cbegin(); i != previous.cend(); ++i) {
            if (!current.contains(i.key())) {
                changes.insert(i.key());
                changed = true;
            }
        }
        return changed;
    }

    template<typename Record>
    void scanTree(const QString &root, const LiveSettings *filter, QSet<QString> &directories, Record record, const build_tasks *tasks = nullptr)
    {
        QStringList queue{root};
        for (qsizetype i = 0; i < queue.size(); i++) {
            const QString directory = queue[i];
            if ((filter && filter->ignores(directory)) ||
                (tasks && !build_tasks_watch(tasks, directory.toUtf8().constData(), TRUE)))
                continue;
            directories.insert(directory);
            const auto entries = QDir(directory).entryInfoList(QDir::Dirs | QDir::Files | QDir::Hidden |
                                                               QDir::NoDotAndDotDot | QDir::NoSymLinks);
            for (const auto &entry : entries) {
                if (entry.isDir()) {
                    const QString name = entry.fileName().toLower();
                    if (!entry.isJunction() && !name.startsWith(".swatch-") && name != ".git" && name != "node_modules")
                        queue.append(entry.absoluteFilePath());
                } else if (!entry.fileName().startsWith(".swatch-", Qt::CaseInsensitive) &&
                           (!filter || !filter->ignores(entry.absoluteFilePath())))
                    record(entry);
            }
        }
    }

    QStringList scssRoots() const
    {
        QStringList roots;
        const auto add = [&roots](QString path) {
            // Canonicalize roots and recover when a source folder is recreated.
            while (!QFileInfo(path).isDir()) {
                const auto above = QDir::cleanPath(QDir(path).absoluteFilePath(".."));
                if (above == path || QDir(above).isRoot())
                    return; // Do not scan a whole drive because of a missing folder.
                path = above;
            }
            path = QFileInfo(path).canonicalFilePath();
            if (path.isEmpty())
                return;
            for (qsizetype i = 0; i < roots.size();) {
                if (under(path, roots[i]))
                    return;
                if (under(roots[i], path))
                    roots.removeAt(i);
                else
                    ++i;
            }
            roots.append(path);
        };
        if (!project.watch.isEmpty())
            add(project.watch);
        for (const auto &target : project.targets)
            add(QFileInfo(target.input).absolutePath());
        return roots;
    }

    void checkChanges(bool ownBuild, bool initialize = false)
    {
        if (!running)
            return;
        QSet<QString> directories, watchedFiles;
        Snapshot scss, pages, outputs, taskFiles;
        const auto add = [&watchedFiles](Snapshot &snapshot, const QFileInfo &entry) {
            const QString path = entry.absoluteFilePath();
            watchedFiles.insert(path);
            snapshot.insert(path, {entry.size(), entry.lastModified()});
        };
        if (!project.targets.isEmpty()) {
            for (const auto &root : scssRoots())
                scanTree(root, &project.scssFilter, directories, [&](const QFileInfo &entry) {
                    if (entry.suffix().compare("scss", Qt::CaseInsensitive) == 0)
                        add(scss, entry);
                });
        }
        if (preview) {
            scanTree(project.live.root, &project.live, directories, [&](const QFileInfo &entry) {
                const QString suffix = entry.suffix().toLower();
                if (suffix != "scss" && project.live.extensions.contains(suffix) &&
                    !build_tasks_javascript_input(project.tasks.get(), entry.absoluteFilePath().toUtf8().constData())) {
                    const bool generated = project.live.outputs.contains(entry.absoluteFilePath().toCaseFolded());
                    add(generated ? outputs : pages, entry);
                }
            });
        }
        auto *tasks = project.tasks.get();
        if (build_tasks_watch(tasks, project.directory.toUtf8().constData(), TRUE)) {
            scanTree(project.directory, nullptr, directories, [&](const QFileInfo &entry) {
                if (build_tasks_watch(tasks, entry.absoluteFilePath().toUtf8().constData(), FALSE))
                    add(taskFiles, entry);
            }, tasks);
        }
        if (!initialize) {
            QSet<QString> changed;
            collectChanges(taskSnapshot, taskFiles, changed);
            for (const auto &path : changed)
                build_tasks_changed(tasks, path.toUtf8().constData(), FALSE);
            if (build_tasks_pending(tasks) && !taskTimer.isActive())
                taskTimer.start();
        }
        taskSnapshot = std::move(taskFiles);
        syncPaths(files.directories(), directories);
        syncPaths(files.files(), watchedFiles);
        if (!initialize) {
            if (collectChanges(scssSnapshot, scss, scssChanges))
                timer.start();
            const bool changedPages = collectChanges(pageSnapshot, pages, pageChanges);
            const bool changedOutputs = !ownBuild && collectChanges(outputSnapshot, outputs, pageChanges);
            if (changedPages || changedOutputs) {
                pagePending = true;
                pageTimer.start();
            }
        }
        scssSnapshot = std::move(scss);
        pageSnapshot = std::move(pages);
        outputSnapshot = std::move(outputs);
    }

    void build()
    {
        if (!running || project.targets.isEmpty())
            return;
        if (worker.state() != QProcess::NotRunning) {
            pending = true;
            return;
        }
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("SWATCH_SERVICE_PROJECT", alias);
        worker.setProcessEnvironment(environment);
        buildWarnings = false;
        buildDiagnostics.clear();
        buildChanges.swap(scssChanges);
        log("Сборка SCSS…");
        worker.start(applicationFile("swatch"), {"--once", "--scss-only", "--config", project.config});
    }

    void updateTray()
    {
        tray.setIcon(QIcon(QCoreApplication::applicationDirPath() + (running ? "/icons/icon.svg" : "/icons/swatch-s.svg")));
        menu.setProject(project.name, project.description);
        const QString details = project.description.isEmpty() ? QString() : "\n" + project.description;
        tray.setToolTip("Swatch — " + project.name + details +
                        (running ? "\nНаблюдение запущено" : "\nНаблюдение приостановлено"));
        toggle->setText(running ? "Приостановить наблюдение" : "Возобновить наблюдение");
        toggle->setIcon(swatch::breezeIcon(running ? "media-playback-stopped" : "media-playback-playing"));
        browser->setVisible(preview != nullptr);
        tray.setVisible(project.tray || notificationTimer.isActive());
    }

    void pause()
    {
        running = false;
        pending = false;
        pagePending = false;
        scssChanges.clear();
        pageChanges.clear();
        timer.stop();
        scanTimer.stop();
        pageTimer.stop();
        taskTimer.stop();
        build_tasks_stop(project.tasks.get());
        stopPreview();
        const auto watched = files.directories() + files.files();
        if (!watched.isEmpty())
            files.removePaths(watched);
        updateTray();
    }

    void resume()
    {
        running = true;
        startPreview();
        updateTray();
        checkChanges(false, true);
        build_tasks_migrate_images(project.tasks.get(), taskLog, this);
        build_tasks_schedule_builtin(project.tasks.get());
        if (build_tasks_pending(project.tasks.get()))
            taskTimer.start();
        build();
    }

    void reload()
    {
        Project updated;
        QString error;
        if (!parseProject(project.config, alias, updated, error)) {
            reportError(error);
            return;
        }
        if (project.live.routes || updated.live.routes || project.live.upstream != updated.live.upstream || project.live.port != updated.live.port ||
            project.live.staticSite != updated.live.staticSite || project.live.lan != updated.live.lan)
            stopPreview();
        pagePending = false;
        pageChanges.clear();
        pageTimer.stop();
        if (project.phpLog != updated.phpLog)
            php_log_watch_start(&phpWatch, updated.phpLog.constData());
        taskTimer.stop();
        build_tasks_stop(project.tasks.get());
        project = std::move(updated);
        resume();
    }

    void settings()
    {
        if (editor.state() == QProcess::NotRunning)
            editor.start(applicationFile("swatch-settings"), {project.config, alias, "--from-tray"});
    }

    Project project;
    QString alias, key;
    QFileSystemWatcher files;
    Snapshot scssSnapshot, pageSnapshot, outputSnapshot, taskSnapshot;
    QSet<QString> scssChanges, buildChanges, pageChanges;
    QTimer timer, scanTimer, pageTimer, diagnosticsTimer, notificationTimer, taskTimer;
    struct php_log_watch phpWatch{};
    QProcess worker, editor;
    QByteArray buildDiagnostics;
    swatch::TrayMenu menu;
    QSystemTrayIcon tray;
    QAction *toggle = nullptr;
    QAction *browser = nullptr;
    QLocalServer server;
    struct live_server *preview = nullptr;
    bool running = false, pending = false, pagePending = false, buildWarnings = false;
};

bool contact(const QString &key, const QByteArray &command)
{
    QLocalSocket socket;
    socket.connectToServer(key);
    if (!socket.waitForConnected(1000))
        return false;
    socket.write(command + '\n');
    socket.flush();
    return (socket.canReadLine() || socket.waitForReadyRead(3000)) && socket.readLine().trimmed() == "ok";
}

} // namespace

int main(int argc, char **argv)
{
    // The tray starts --once as a helper; it does not need to load a GUI platform.
    const QSet<QByteArray> consoleOnly{"--once", "-o", "--check-config", "--init", "-i",
        "--version", "-v", "--help", "-h", "--status", "-t", "--stop", "-x", "--restart-running", "--logs", "-l", "--task"};
    bool console = false;
    for (int i = 1; i < argc && QByteArray(argv[i]) != "--"; i++)
        console |= consoleOnly.contains(QByteArray(argv[i])) || QByteArray(argv[i]).startsWith("--task=");
    std::unique_ptr<QCoreApplication> app(console ? new QCoreApplication(argc, argv)
                                                  : static_cast<QCoreApplication *>(new QApplication(argc, argv)));
    app->setApplicationName("Swatch");
    app->setApplicationVersion(SWATCH_VERSION);
    QCommandLineParser cli;
    cli.setApplicationDescription("Swatch — наблюдение за SCSS");
    cli.addHelpOption();
    cli.addVersionOption();
    cli.addPositionalArgument("project", "Имя проекта из списка Swatch.");
    cli.addPositionalArgument("directory", "Каталог для --init.", "[directory]");
    cli.addOptions({
        {{"c","config"}, "Использовать указанный swatch.json.", "file"},
        {{"i","init"}, "Создать проект."},
        {"use-existing", "Добавить проект с существующим swatch.json. Используется с --init."},
        {"replace-config", "Заменить swatch.json с резервной копией. Используется с --init --config.", "sha256"},
        {{"o","once"}, "Собрать CSS, JavaScript и изображения один раз."},
        {"task", "Запустить пользовательскую задачу сборки.", "имя"},
        {"check-config", "Проверить настройки."},
        {"project-dir", "Каталог проекта для проверки временного файла настроек.", "directory"},
        {"settings", "Открыть настройки."},
        {"new-project", "Открыть мастер нового проекта."},
        {{"s","start"}, "Запустить наблюдение в трее."},
        {{"t","status"}, "Показать состояние проекта."},
        {{"x","stop"}, "Закрыть проект."},
        {{"r","restart"}, "Перезапустить или запустить проект."},
        {"restart-running", "Перезапустить работающий проект."},
        {{"l","logs"}, "Показать журнал проекта."},
    });
    QCommandLineOption scssOnly("scss-only");
    scssOnly.setFlags(QCommandLineOption::HiddenFromHelp);
    cli.addOption(scssOnly);
    cli.process(*app);
    if (cli.isSet(scssOnly) && !cli.isSet("once")) {
        out("Параметр --scss-only используется вместе с --once.", stderr);
        return 1;
    }

    QString alias = cli.positionalArguments().value(0);
    const QString explicitConfig = cli.value("config");
    const bool runTask = cli.isSet("task");
    if (runTask) {
        const QStringList actions{"init", "once", "check-config", "settings", "new-project", "start",
                                   "status", "stop", "restart", "restart-running", "logs"};
        for (const auto &action : actions) {
            if (cli.isSet(action)) {
                out("Опцию --task нужно использовать отдельно от других действий.", stderr);
                return 1;
            }
        }
    }
    const bool useExisting = cli.isSet("use-existing");
    const bool replace = cli.isSet("replace-config");
    const QByteArray digest = cli.value("replace-config").toLatin1();
    if ((useExisting || replace) && !cli.isSet("init")) {
        out("Укажи --init для подключения или замены файла настроек.", stderr);
        return 1;
    }
    if (cli.isSet("init")) {
        if ((useExisting && (!explicitConfig.isEmpty() || replace)) ||
            (replace && (explicitConfig.isEmpty() || digest.size() != 64))) {
            out("Недопустимое сочетание параметров --init.", stderr);
            return 1;
        }
        QString error;
        if (!initProject(alias, QFileInfo(cli.positionalArguments().value(1, ".")).canonicalFilePath(),
                         explicitConfig, error, useExisting, digest)) {
            out(error, stderr);
            return 1;
        }
        return 0;
    }
    if (cli.isSet("new-project"))
        return QProcess::execute(applicationFile("swatch-settings"), {"--new-project"});

    QString path = explicitConfig;
    if (path.isEmpty() && !alias.isEmpty())
        path = configFor(alias);
    if (path.isEmpty() && alias.isEmpty() && QFileInfo::exists("swatch.json"))
        path = "swatch.json";
    if (path.isEmpty() && alias.isEmpty() && explicitConfig.isEmpty() && !console && !cli.isSet("settings")) {
        alias = chooseProject();
        if (alias.isEmpty())
            return 0;
        path = configFor(alias);
    }
    path = QFileInfo(path).canonicalFilePath();
    if (path.isEmpty()) {
        out("Проект не найден. Запусти swatch --new-project или укажи --config.", stderr);
        return 1;
    }
    if (alias.isEmpty())
        alias = qEnvironmentVariable("SWATCH_SERVICE_PROJECT", "Swatch");
    if (cli.isSet("settings"))
        return QProcess::execute(applicationFile("swatch-settings"), {path, alias});
    const QString key = projectKey(path);
    if (cli.isSet("logs")) {
        out(QString::fromUtf8(readFile(statePath(key + ".log"))));
        return 0;
    }
    if (cli.isSet("status") || cli.isSet("stop") || cli.isSet("restart-running")) {
        const QByteArray action = cli.isSet("stop") ? "stop" : cli.isSet("restart-running") ? "reload" : "status";
        const bool running = contact(key, action);
        if (action == "status" || !running)
            out(running ? "Swatch запущен." : "Swatch для этого проекта не запущен.", running ? stdout : stderr);
        return running ? 0 : 1;
    }

    Project project;
    QString error, checkDirectory;
    if (cli.isSet("project-dir")) {
        checkDirectory = QFileInfo(cli.value("project-dir")).canonicalFilePath();
        if (!cli.isSet("check-config") || !QFileInfo(checkDirectory).isDir()) {
            out("Для --project-dir укажи существующий каталог и используй --check-config.", stderr);
            return 1;
        }
    }
    const bool checkRuntime = !cli.isSet("once") || cli.isSet("check-config");
    if (!parseProject(path, alias, project, error, checkDirectory, checkRuntime)) {
        if (!console)
            QMessageBox::warning(nullptr, "Swatch", error);
        out(error, stderr);
        return 1;
    }
    if (cli.isSet("check-config")) {
        bool missing = false;
        for (const Target &target : project.targets) {
            if (QFileInfo(target.input).isFile())
                continue;
            out(QString("Проект «%1». Не найден SCSS-файл:\n%2")
                    .arg(project.name, QDir::toNativeSeparators(target.input)), stderr);
            missing = true;
        }
        if (!project.javascriptEntry.isEmpty() && !QFileInfo(project.javascriptEntry).isFile()) {
            out(QString("Проект «%1». Не найден JavaScript-файл (javascript.entry):\n%2")
                    .arg(project.name, QDir::toNativeSeparators(project.javascriptEntry)), stderr);
            missing = true;
        }
        return missing ? 1 : 0;
    }
    const bool once = cli.isSet("once");
    const int css = once && !project.targets.isEmpty() ? buildProject(project) : 0;
    if (once && (cli.isSet(scssOnly) || (!project.builtin && !build_tasks_has_legacy_images(project.tasks.get()))))
        return css;
    if (once || runTask) {
        const QString original = runTask && cli.value("task") == "images"
            ? qEnvironmentVariable("SWATCH_IMAGE_PROJECT") : QString();
        QString logPath = statePath((original.isEmpty() ? key : projectKey(original)) + ".log");
        if (!QDir().mkpath(QFileInfo(logPath).absolutePath())) {
            out("Не удалось открыть журнал проекта.", stderr);
            return 1;
        }
        struct TaskLog { QString path; LogLimits limits; } taskLog{logPath, project.logLimits};
        const auto writeTaskLog = [](const char *message, void *data) {
            const auto &log = *static_cast<const TaskLog *>(data);
            writeProjectLog(log.path, QString::fromUtf8(message), log.limits);
        };
        if (runTask)
            return build_tasks_run(project.tasks.get(), cli.value("task").toUtf8().constData(),
                                   writeTaskLog, &taskLog, nullptr);
        const int js = build_tasks_run_builtin(project.tasks.get(), writeTaskLog, &taskLog, nullptr);
        return css || js ? 1 : 0;
    }

    QFileInfo state(statePath(key + ".lock"));
    if (!QDir().mkpath(state.absolutePath()))
        return 1;
    auto lock = std::make_unique<QLockFile>(state.absoluteFilePath());
    lock->setStaleLockTime(0);
    if (!lock->tryLock()) {
        if (!contact(key, cli.isSet("restart") ? "reload" : "settings")) {
            QMessageBox::warning(nullptr, "Swatch", "Проект уже запускается или занят другим процессом.");
            return 1;
        }
        return 0;
    }
    QApplication::setQuitOnLastWindowClosed(false);
    Watcher::Selection current{std::move(project), alias, key, std::move(lock)};
    for (;;) {
        QLocalServer::removeServer(current.key);
        Watcher watcher(std::move(current.project), current.alias, current.key);
        if (!watcher.start()) {
            QMessageBox::warning(nullptr, "Swatch", "Не удалось запустить наблюдение за проектом.");
            return 1;
        }
        const int result = app->exec();
        if (!watcher.next.lock) return result;
        current = std::move(watcher.next);
    }
}
