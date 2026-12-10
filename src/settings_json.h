#ifndef SWATCH_SETTINGS_JSON_H
#define SWATCH_SETTINGS_JSON_H

#include <QByteArray>
#include <QCoreApplication>
#include <QProcess>
#include <QRegularExpression>
#include <QString>
#include <QUrl>
#include <json-c/json.h>
#include <memory>
#ifdef Q_OS_WIN
#include <QCryptographicHash>
#include <QDir>
#include <QStandardPaths>
#include <qt_windows.h>
#endif

namespace swatch {

using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;

inline json_object *member(json_object *object, const char *key)
{
    json_object *value = nullptr;
    json_object_object_get_ex(object, key, &value);
    return value;
}

inline QString stringValue(json_object *value, const QString &fallback = {})
{
    return json_object_is_type(value, json_type_string)
        ? QString::fromUtf8(json_object_get_string(value), json_object_get_string_len(value))
        : fallback;
}

inline QString cssProcessor(json_object *config)
{
    const auto enabled = [](json_object *value) {
        return json_object_is_type(value, json_type_object) || json_object_get_boolean(value);
    };
    return stringValue(member(config, "cssProcessor"), enabled(member(config, "lightningCss")) ? "lightning" :
                       enabled(member(config, "autoprefixer")) ? "autoprefixer" : "none");
}

inline QUrl sourceSiteUrl(QString input, const QString &project)
{
    if (input.contains("{name}")) {
        static const QRegularExpression hostname(QStringLiteral(R"(\A[A-Za-z0-9.-]+\z)"));
        if (!hostname.match(project).hasMatch())
            return {};
        input.replace("{name}", project);
    }
    const QUrl url(input, QUrl::StrictMode);
    if (!url.isValid() || (url.scheme() != "http" && url.scheme() != "https") || url.host().isEmpty()
        || url.authority().contains('@') || url.hasQuery() || url.hasFragment() || url.port() == 0)
        return {};
    return url;
}

inline Json parseConfig(const QByteArray &bytes)
{
    std::unique_ptr<json_tokener, decltype(&json_tokener_free)> parser(json_tokener_new(), json_tokener_free);
    Json result(json_tokener_parse_ex(parser.get(), bytes.constData(), bytes.size() + 1), json_object_put);
    const auto end = json_tokener_get_parse_end(parser.get());
    if (json_tokener_get_error(parser.get()) != json_tokener_success
        || (end < size_t(bytes.size()) && !bytes.mid(end).trimmed().isEmpty()))
        result.reset();
    return result;
}


inline QString applicationFile(const QString &name)
{
    QString path = QCoreApplication::applicationDirPath() + '/' + name;
#ifdef Q_OS_WIN
    path += ".exe";
#endif
    return path;
}

inline QString settingsLockPath(const QString &path)
{
#ifdef Q_OS_WIN
    const QString folder = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/locks";
    if (!QDir().mkpath(folder))
        return {};
    const QByteArray normalized = QDir::cleanPath(path).toCaseFolded().toUtf8();
    return QDir(folder).filePath(QString::fromLatin1(QCryptographicHash::hash(normalized,
                                                                            QCryptographicHash::Sha256).toHex()) + ".lock");
#else
    return path + ".swatch-lock";
#endif
}

inline void hideConsoleWindow(QProcess &process)
{
#ifdef Q_OS_WIN
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#else
    Q_UNUSED(process);
#endif
}

} // namespace swatch

#endif
