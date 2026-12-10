#ifndef SWATCH_LOG_FILE_READER_H
#define SWATCH_LOG_FILE_READER_H

#include <QFile>
#include <QFileInfo>
#include <QVariantMap>

struct LogFilePosition {
    qint64 offset = 0;
    QByteArray anchor;

    static LogFilePosition at(QFile &file, qint64 offset)
    {
        const qint64 length = qMin(offset, qint64(64));
        if (!file.seek(offset - length))
            return {};
        return {offset, file.read(length)};
    }

    bool matches(QFile &file) const
    {
        return offset >= 0 && offset <= file.size() && anchor.size() == qMin(offset, qint64(64)) &&
            file.seek(offset - anchor.size()) && file.read(anchor.size()) == anchor;
    }

    QVariantMap save() const
    {
        return {{QStringLiteral("offset"), offset}, {QStringLiteral("anchor"), anchor}};
    }

    static LogFilePosition load(const QVariantMap &data)
    {
        return {data.value(QStringLiteral("offset")).toLongLong(), data.value(QStringLiteral("anchor")).toByteArray()};
    }
};

class LogFileReader
{
public:
    static LogFilePosition end(const QString &path)
    {
        QFile file(path);
        if (!QFileInfo(path).isFile() || !file.open(QIODevice::ReadOnly))
            return {};
        return LogFilePosition::at(file, file.size());
    }

    void reset(const LogFilePosition &from = {})
    {
        cutoff = from;
        initialized = false;
        pending.clear();
    }

    template<typename Line, typename Reset>
    void poll(const QString &path, int initialLines, Line add, Reset resetDiagnostic)
    {
        QFile file(path);
        if (!QFileInfo(path).isFile() || !file.open(QIODevice::ReadOnly))
            return;
        constexpr qint64 limit = 256 * 1024;
        if (!initialized || !position.matches(file)) {
            resetDiagnostic();
            pending.clear();
            qint64 start = qMax(qint64(0), file.size() - limit);
            if (cutoff.offset > start && cutoff.matches(file))
                start = cutoff.offset;
            if (!file.seek(start))
                return;
            if (start && start != cutoff.offset)
                file.readLine(limit);
            start = file.pos();
            pending = file.read(limit);
            position = LogFilePosition::at(file, start + pending.size());
            pendingOffset = start;
            if (initialLines > 0) {
                int lines = initialLines;
                for (qsizetype cursor = pending.size(); cursor > 0;) {
                    if (pending[--cursor] == '\n' && --lines < 0) {
                        pending.remove(0, cursor + 1);
                        pendingOffset += cursor + 1;
                        break;
                    }
                }
            }
            initialized = true;
        } else {
            if (file.size() == position.offset)
                return;
            if (!file.seek(position.offset))
                return;
            const QByteArray chunk = file.read(limit);
            if (chunk.isEmpty())
                return;
            pending += chunk;
            position = LogFilePosition::at(file, position.offset + chunk.size());
        }
        qsizetype start = 0;
        for (qsizetype end; (end = pending.indexOf('\n', start)) >= 0; start = end + 1)
            add(pending.sliced(start, end - start), pendingOffset + start);
        if (pending.size() - start > 1024 * 1024) {
            add(pending.sliced(start), pendingOffset + start);
            start = pending.size();
        }
        pending.remove(0, start);
        pendingOffset += start;
    }

private:
    bool initialized = false;
    LogFilePosition cutoff, position;
    qint64 pendingOffset = 0;
    QByteArray pending;
};

#endif
