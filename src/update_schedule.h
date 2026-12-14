#pragma once
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QLockFile>
#include <QSaveFile>
#include <QStandardPaths>

namespace swatch {

inline QString updatePreference()
{
#ifdef Q_OS_WIN
    return QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)).filePath("updates.enabled");
#else
    return QDir(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)).filePath("swatch/updates.enabled");
#endif
}

// The flag belongs to the user, not to a project. Reserve the daily slot before networking.
inline bool scheduleUpdate(const QString &path, bool enable, bool automatic = false,
                           qint64 now = QDateTime::currentSecsSinceEpoch())
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return false;
    QLockFile lock(path + ".lock");
    if (!lock.tryLock(automatic ? 0 : 500) || QFileInfo(path).isSymLink())
        return false;
    if (!enable)
        return !QFileInfo::exists(path) || QFile::remove(path);
    if (automatic) {
        QFile file(path);
        if (!QFileInfo(path).isFile() || !file.open(QIODevice::ReadOnly))
            return false;
        const qint64 last = file.read(32).trimmed().toLongLong();
        if (last > 0 && last <= now && now - last < 86400)
            return false;
    }
    QSaveFile out(path);
    const auto stamp = QByteArray::number(now);
    return out.open(QIODevice::WriteOnly) && out.write(stamp) == stamp.size() && out.commit();
}

}
