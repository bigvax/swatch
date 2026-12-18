#pragma once
#include "settings_json.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QSaveFile>
#include <QStandardPaths>

#ifdef Q_OS_LINUX
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace swatch {

#ifndef Q_OS_WIN
inline QString userRegistry()
{
    return QDir(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation))
        .filePath("swatch/projects.json");
}

#endif

#ifdef Q_OS_LINUX
inline QString removeProjectEntry(const QString &alias, const QString &config)
{
    const QString target = userRegistry();
    const QString folder = QFileInfo(target).absolutePath();
    if (!QDir().mkpath(folder))
        return "Не удалось создать каталог " + folder;
    // Use the same directory lock as swatch --init.
    QFile lock;
    int fd = ::open(QFile::encodeName(folder), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 || !lock.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        if (fd >= 0) ::close(fd);
        return "Не удалось открыть каталог " + folder;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0)
        return "Список проектов занят. Повтори попытку.";
    QFile input(QFileInfo::exists(target) ? target : applicationFile("projects.json"));
    if (!input.open(QIODevice::ReadOnly)) return input.errorString();
    auto registry = parseConfig(input.readAll());
    if (input.error() != QFileDevice::NoError || !json_object_is_type(registry.get(), json_type_object))
        return "Не удалось прочитать список проектов.";
    const auto key = alias.toUtf8();
    const QString dir = stringValue(member(registry.get(), key.constData()));
    if (!QDir::isAbsolutePath(dir) || QDir(dir).filePath("swatch.json") != config)
        return "Запись изменилась. Открой список проектов заново.";
    json_object_object_del(registry.get(), key.constData());
    QByteArray data(json_object_to_json_string_ext(registry.get(), JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE));
    data += '\n';
    QSaveFile output(target);
    if (!output.open(QIODevice::WriteOnly) || output.write(data) != data.size() || !output.commit())
        return output.errorString();
    return {};
}
#endif

inline QMap<QString, QString> projectSamples(bool *showEmpty = nullptr)
{
    if (showEmpty) *showEmpty = true;
#ifdef Q_OS_WIN
    const QDir root(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation));
    const QString path = root.filePath("projects.json");
#else
    QString path = userRegistry();
    if (!QFileInfo::exists(path))
        path = applicationFile("projects.json");
#endif
    QFile file(path);
    QMap<QString, QString> samples;
    if (!file.open(QIODevice::ReadOnly))
        return samples;
    auto registry = parseConfig(file.readAll());
    if (json_object_is_type(registry.get(), json_type_object)) {
        auto *option = member(registry.get(), "showEmptyProjects");
        if (showEmpty && json_object_is_type(option, json_type_boolean))
            *showEmpty = json_object_get_boolean(option);
        json_object_object_foreach(registry.get(), alias, folder) {
            if (!json_object_is_type(folder, json_type_string)) continue;
            const QString dir = stringValue(folder);
            if (QDir::isAbsolutePath(dir))
                samples.insert(QString::fromUtf8(alias), QDir(dir).filePath("swatch.json"));
        }
    }
    return samples;
}

// Only change paths understood by Swatch. Never rewrite URLs or command arguments.
inline bool makePortable(json_object *cfg, const QDir &base, QString &error)
{
    if (!json_object_is_type(cfg, json_type_object) ||
        !(member(cfg, "targets") || member(cfg, "liveReload") || member(cfg, "images") || member(cfg, "disabledImages") ||
          member(cfg, "javascript") || member(cfg, "tasks") || member(cfg, "watch"))) {
        error = "Выбери настройки одного проекта Swatch.";
        return false;
    }
    const QDir root(base.absoluteFilePath(QDir::fromNativeSeparators(stringValue(member(cfg, "projectRoot"), "."))));
    auto relative = [&](QString path) {
        if (path.isEmpty()) return path;
        path.replace('\\', '/');
        QString result = QDir::cleanPath(QDir::isAbsolutePath(path) ? root.relativeFilePath(path) : path);
        if (result == ".." || result.startsWith("../") || QDir::isAbsolutePath(result) ||
            result.contains(':') || result.contains(QChar::Null))
            error = "Укажи путь внутри проекта вместо внешнего пути.\n" + path;
        return result;
    };
    auto put = [](json_object *obj, const char *key, const QString &value) {
        json_object_object_add(obj, key, json_object_new_string(value.toUtf8().constData()));
    };
    auto field = [&](json_object *obj, const char *key) {
        auto *item = member(obj, key);
        if (json_object_is_type(item, json_type_string))
            put(obj, key, relative(stringValue(item)));
    };
    auto paths = [&](json_object *obj, const char *key = "watch") {
        auto *list = member(obj, key);
        if (json_object_is_type(list, json_type_array)) {
            for (size_t i = 0; i < json_object_array_length(list); ++i) {
                auto *entry = json_object_array_get_idx(list, i);
                if (json_object_is_type(entry, json_type_string))
                    json_object_array_put_idx(list, i, json_object_new_string(relative(stringValue(entry)).toUtf8().constData()));
            }
        }
    };
    auto *live = member(cfg, "liveReload");
    auto *js = member(cfg, "javascript");
    field(cfg, "watch");
    field(cfg, "phpErrorLog");
    field(live, "watch");
    field(live, "staticRoot");
    field(js, "entry");
    field(js, "output");
    paths(js);
    paths(cfg, "scssExclude");
    for (const auto *section : {"images", "disabledImages"}) {
        field(member(cfg, section), "input");
        field(member(cfg, section), "output");
    }
    if (auto *tasks = member(cfg, "tasks"); json_object_is_type(tasks, json_type_object)) {
        json_object_object_foreach(tasks, key, task) {
            (void)key;
            paths(task);
        }
    }
    for (bool scss : {true, false}) {
        auto *parent = scss ? cfg : live;
        const char *key = scss ? "targets" : "staticRoutes";
        auto *entries = member(parent, key);
        if (!json_object_is_type(entries, json_type_object))
            continue;
        Json mapped(json_object_new_object(), json_object_put);
        json_object_object_foreach(entries, input, output) {
            QString name = QString::fromUtf8(input);
            if (scss) name = relative(name);
            const auto encoded = name.toUtf8();
            if (!json_object_is_type(output, json_type_string) || member(mapped.get(), encoded.constData())) {
                error = "Проверь совпадающие пути и значения в разделе " + QString::fromLatin1(key);
                return false;
            }
            put(mapped.get(), encoded.constData(), relative(stringValue(output)));
        }
        json_object_object_add(parent, key, mapped.release());
    }
    json_object_object_del(cfg, "projectRoot");
    return error.isEmpty();
}

inline void filterSampleRoutes(json_object *cfg, const QDir &destination)
{
    auto *live = member(cfg, "liveReload");
    auto *routes = member(live, "staticRoutes");
    if (!json_object_is_type(routes, json_type_object))
        return;

    json_object_object_foreach(routes, key, value) {
        const QString path = stringValue(value);
        if (path.isEmpty() || !QFileInfo(destination, path).isDir())
            json_object_object_del(routes, key);
    }
    if (json_object_object_length(routes) == 0)
        json_object_object_del(live, "staticRoutes");
}

// Run only after makePortable has rebased the sample's paths.
inline void adaptSample(json_object *cfg, const QDir &destination)
{
    filterSampleRoutes(cfg, destination);
    auto hasDirectory = [&](json_object *obj, const char *key) {
        const QString path = stringValue(member(obj, key));
        return !path.isEmpty() && QFileInfo(destination, path).isDir();
    };
    for (auto *section : {cfg, member(cfg, "liveReload")}) {
        if (member(section, "watch") && !hasDirectory(section, "watch"))
            json_object_object_add(section, "watch", json_object_new_string("."));
    }
    if (auto *targets = member(cfg, "targets"); json_object_is_type(targets, json_type_object)) {
        json_object_object_foreach(targets, input, output) {
            (void)output;
            if (!QFileInfo(destination, QString::fromUtf8(input)).isFile())
                json_object_object_del(targets, input);
        }
    }
    if (auto *images = member(cfg, "images"); images && !hasDirectory(images, "input")) {
        json_object_object_add(cfg, "disabledImages", json_object_get(images));
        json_object_object_del(cfg, "images");
    }
    if (auto *js = member(cfg, "javascript"); js &&
        !QFileInfo(destination, stringValue(member(js, "entry"))).isFile())
        json_object_object_del(cfg, "javascript");
}

inline bool sampleNeedsSetup(json_object *cfg)
{
    auto populated = [](json_object *object) {
        return json_object_is_type(object, json_type_object) && json_object_object_length(object);
    };
    auto *live = member(cfg, "liveReload");
    return !populated(member(cfg, "targets")) && !member(cfg, "javascript") && !member(cfg, "images")
        && !member(live, "staticRoot") && !populated(member(live, "staticRoutes"))
        && !populated(member(live, "proxyRoutes"));
}

inline void prepareSample(json_object *cfg, const QString &name, bool tasks)
{
    json_object_object_add(cfg, "name", json_object_new_string(name.toUtf8().constData()));
    if (!tasks)
        json_object_object_del(cfg, "tasks");
    auto disable = [](json_object *obj, const char *key) {
        if (member(obj, key))
            json_object_object_add(obj, key, json_object_new_boolean(false));
    };
    disable(member(cfg, "liveReload"), "lan");
    for (const auto *section : {"images", "disabledImages"})
        for (const auto *key : {"removeStale", "removeMissing", "removeRenamed"})
            disable(member(cfg, section), key);
}

inline bool writeTemplate(const QString &path, const QString &source, const QByteArray &bytes, QString &error)
{
    const QFileInfo target(path);
    const auto name = target.fileName().toLower();
    if (target.isSymLink() || target == QFileInfo(source) || name == "swatch.json" || name == "projects.json") {
        error = "Выбери отдельный файл, например swatch-template.json.";
        return false;
    }
    QSaveFile output(path);
    if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() || !output.commit()) {
        error = output.errorString();
        return false;
    }
    return true;
}
}
