#ifndef SWATCH_PROJECT_LOG_H
#define SWATCH_PROJECT_LOG_H

#include "settings_json.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>

namespace swatch {

struct LogLimits {
    static constexpr int MaxArchives = 10;
    int rows = 5000;
    int mib = 5;
    int archives = 3;

    static LogLimits from(json_object *config)
    {
        LogLimits result;
        auto read = [config](const char *key, int &value, int minValue, int maxValue) {
            auto *field = member(config, key);
            if (json_object_is_type(field, json_type_int)) {
                const auto n = json_object_get_int64(field);
                if (n >= minValue && n <= maxValue)
                    value = int(n);
            }
        };
        read("logMaxRows", result.rows, 100, 50000);
        read("logMaxMiB", result.mib, 1, 100);
        read("logArchives", result.archives, 0, MaxArchives);
        return result;
    }
};

// Call only under the per-project writer lock. Never follow archive symlinks.
inline bool rotateLog(const QString &path, int keep, bool rotate)
{
    const QString folder = path + ".archives";
    const QFileInfo directory(folder);
    if (directory.isSymLink() || (directory.exists() && !directory.isDir()))
        return false;
    if (!directory.exists() && (!rotate || !keep))
        return true;
    if (!directory.exists() && !QDir().mkdir(folder))
        return false;
    auto slot = [&](int index) { return folder + "/" + QString::number(index) + ".log"; };
    for (int i = 1; i <= LogLimits::MaxArchives; ++i) {
        const QFileInfo info(slot(i));
        if (info.isSymLink() || (info.exists() && !info.isFile()))
            return false;
    }
    for (int i = LogLimits::MaxArchives; i >= 1; --i) {
        const QString source = slot(i);
        if (!QFileInfo::exists(source))
            continue;
        if (i > keep || (rotate && i == keep)) {
            if (!QFile::remove(source))
                return false;
        } else if (rotate && !QFile::rename(source, slot(i + 1))) {
            return false;
        }
    }
    return !rotate || !keep || QFile::rename(path, slot(1));
}

inline bool appendLog(const QString &path, const QByteArray &data, const LogLimits &limits)
{
    if (data.isEmpty())
        return true;
    QLockFile lock(path + ".write.lock");
    if (!lock.tryLock(5000))
        return false;
    const QFileInfo info(path);
    if (info.isSymLink() || (info.exists() && !info.isFile()))
        return false;
    const qint64 capacity = qint64(limits.mib) * 1024 * 1024;
    qint64 size = info.size();
    QFile file(path);
    // Split batches only between records. Keep a single oversized line intact.
    for (qsizetype start = 0; start < data.size();) {
        qsizetype end = data.indexOf('\n', start);
        end = end < 0 ? data.size() : end + 1;
        const bool rotate = size && size + end - start > capacity;
        if (rotate)
            file.close();
        if (!file.isOpen()) {
            if (!rotateLog(path, limits.archives, rotate))
                return false;
            auto mode = QIODevice::WriteOnly | QIODevice::Append;
            if (rotate && !limits.archives)
                mode = QIODevice::WriteOnly | QIODevice::Truncate;
            if (!file.open(mode, QFileDevice::ReadOwner | QFileDevice::WriteOwner))
                return false;
            if (rotate)
                size = 0;
        }
        if (file.write(data.constData() + start, end - start) != end - start)
            return false;
        size += end - start;
        start = end;
    }
    return file.flush();
}
}
#endif
