#pragma once

#include <cstdio>
#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QVersionNumber>
#include <curl/curl.h>

namespace swatch {

struct Release {
    QString version;
    QString page;
    QList<QPair<QString, QString>> downloads;
    QString error;
    bool newer = false;
};

inline Release parseRelease(const QByteArray &data, const QString &installed, bool windows)
{
    Release result;
    const auto object = QJsonDocument::fromJson(data).object();
    const auto tag = object.value("tag_name").toString();
    static const QRegularExpression pattern(R"(\Av?(0|[1-9][0-9]{0,8})\.(0|[1-9][0-9]{0,8})\.(0|[1-9][0-9]{0,8})\z)");
    if (!pattern.match(tag).hasMatch() || !pattern.match(installed).hasMatch() ||
        object.value("draft").toBool(true) || object.value("prerelease").toBool(true)) {
        result.error = "GitHub не вернул сведения о стабильном выпуске.";
        return result;
    }
    result.version = tag.startsWith('v') ? tag.mid(1) : tag;
    result.newer = QVersionNumber::fromString(result.version) > QVersionNumber::fromString(installed);
    const QString base = "https://github.com/bigvax/swatch/releases/";
    result.page = base + "tag/" + tag;
    if (!result.newer)
        return result;

    // Only offer published assets at the expected URLs in the Swatch repository.
    auto offer = [&](const QString &title, const QString &pattern) {
        const QString name = pattern.arg(result.version);
        const QString url = base + "download/" + tag + "/" + name;
        for (const auto &item : object.value("assets").toArray()) {
            const auto asset = item.toObject();
            if (asset.value("name").toString() == name && asset.value("state").toString() == "uploaded"
                && asset.value("browser_download_url").toString() == url) {
                result.downloads.append({title, url});
                return;
            }
        }
    };
    if (windows) {
        offer("Установщик Inno Setup", "swatch-%1-win-x64-setup.exe");
        offer("Портативный ZIP", "swatch-%1-win-x64.zip");
    } else {
        offer("Пакет DEB", "swatch-site_%1-1_amd64.deb");
        offer("Архив tar.gz", "swatch-%1-linux-x86_64.tar.gz");
    }
    return result;
}

inline QString releaseError(CURLcode code, long status)
{
    if (code == CURLE_OPERATION_TIMEDOUT)
        return "Истекло время ожидания ответа GitHub.";
    if (code != CURLE_OK)
        return "Не удалось подключиться к GitHub. Проверь подключение к сети.";
    if (status == 403 || status == 429)
        return "GitHub ограничил доступ. Повтори проверку позже.";
    if (status != 200)
        return QString("Не удалось получить сведения о выпуске (HTTP %1).").arg(status);
    return {};
}

} // namespace swatch

namespace swatch {

// Run in a short-lived helper so DNS and TLS never block the Qt event loop.
inline size_t receiveRelease(char *ptr, size_t size, size_t count, void *context)
{
    auto &bytes = *static_cast<QByteArray *>(context);
    constexpr size_t limit = 1024 * 1024;
    if (!size || count > (limit - size_t(bytes.size())) / size)
        return 0;
    bytes.append(ptr, qsizetype(size * count));
    return size * count;
}

inline int fetchRelease()
{
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        return 1;
    QByteArray bytes;
    CURLcode code = CURLE_FAILED_INIT;
    long status = 0;
    if (auto *curl = curl_easy_init()) {
        curl_easy_setopt(curl, CURLOPT_URL, "https://api.github.com/repos/bigvax/swatch/releases/latest");
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "Swatch/" SWATCH_VERSION);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
#ifdef Q_OS_WIN
        curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, long(CURLSSLOPT_NATIVE_CA));
#endif
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receiveRelease);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &bytes);
        code = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_cleanup(curl);
    }
    curl_global_cleanup();
    const QString error = releaseError(code, status);
    if (!error.isEmpty()) {
        fputs(error.toUtf8().constData(), stderr);
        return 1;
    }
    return fwrite(bytes.constData(), 1, size_t(bytes.size()), stdout) == size_t(bytes.size()) ? 0 : 1;
}

} // namespace swatch
