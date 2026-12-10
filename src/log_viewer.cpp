#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCommandLineParser>
#include <QDateTime>
#include <QFontDatabase>
#include <QFile>
#include <QTimer>
#include <QHBoxLayout>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QShortcut>
#include <QSortFilterProxyModel>
#include <QStandardItemModel>
#include <QVBoxLayout>

#include <algorithm>

namespace {
constexpr int ErrorRole = Qt::UserRole + 1;
constexpr int InitialLines = 100;
constexpr int MaxRows = 5000;
const QString TimeFormat = QStringLiteral("yyyy-MM-dd HH:mm:ss");

class LogFilter : public QSortFilterProxyModel
{
public:
    void setQuery(const QString &text, bool errorsOnly)
    {
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
        beginFilterChange();
#endif
        query = text;
        errors = errorsOnly;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
        endFilterChange(QSortFilterProxyModel::Direction::Rows);
#else
        invalidateFilter();
#endif
    }

protected:
    bool filterAcceptsRow(int row, const QModelIndex &parent) const override
    {
        const QModelIndex index = sourceModel()->index(row, 0, parent);
        return (!errors || index.data(ErrorRole).toBool()) &&
               index.data().toString().contains(query, Qt::CaseInsensitive);
    }

private:
    QString query;
    bool errors = false;
};

QString journalMessage(const QJsonValue &value)
{
    if (value.isString())
        return value.toString();
    if (value.isArray()) {
        const auto array = value.toArray();
        QByteArray bytes;
        for (const auto &element : array) {
            if (!element.isDouble())
                return journalMessage(element);
            bytes += char(element.toInt());
        }
        return QString::fromUtf8(bytes);
    }
    return QStringLiteral("[Сообщение недоступно]");
}

class LogViewer : public QWidget
{
public:
    LogViewer(const QString &project, const QString &unit, const QString &file)
        : journal(!unit.isEmpty())
    {
        setWindowTitle(QStringLiteral("Журнал проекта — %1").arg(project));
        resize(920, 530);
        setMinimumSize(540, 330);

        search = new QLineEdit(this);
        search->setObjectName(QStringLiteral("logSearch"));
        search->setPlaceholderText(QStringLiteral("Поиск по журналу"));
        search->setClearButtonEnabled(true);
        onlyErrors = new QCheckBox(QStringLiteral("Только ошибки"), this);
        onlyErrors->setObjectName(QStringLiteral("logErrors"));
        copy = new QPushButton(QStringLiteral("Копировать"), this);
        copy->setObjectName(QStringLiteral("logCopy"));
        copy->setToolTip(QStringLiteral("Копировать выделенные строки или результаты поиска"));
        latest = new QPushButton(QStringLiteral("К последней записи"), this);
        latest->setObjectName(QStringLiteral("logLatest"));

        auto *toolbar = new QHBoxLayout;
        toolbar->addWidget(search, 1);
        toolbar->addWidget(onlyErrors);
        toolbar->addWidget(copy);

        view = new QListView(this);
        view->setObjectName(QStringLiteral("logRows"));
        view->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        view->setAlternatingRowColors(true);
        view->setUniformItemSizes(true);
        view->setTextElideMode(Qt::ElideNone);
        view->setEditTriggers(QAbstractItemView::NoEditTriggers);
        view->setSelectionMode(QAbstractItemView::ExtendedSelection);
        // Some platform palettes use the same colour for both row roles.
        QPalette rowPalette = view->palette();
        for (auto group : {QPalette::Active, QPalette::Inactive}) {
            const QColor base = rowPalette.color(group, QPalette::Base);
            if (base == rowPalette.color(group, QPalette::AlternateBase)) {
                const QColor ink = rowPalette.color(group, QPalette::Text);
                rowPalette.setColor(group, QPalette::AlternateBase,
                    QColor::fromRgbF(0.94 * base.redF() + 0.06 * ink.redF(),
                                     0.94 * base.greenF() + 0.06 * ink.greenF(),
                                     0.94 * base.blueF() + 0.06 * ink.blueF()));
            }
        }
        view->setPalette(rowPalette);
        filter.setSourceModel(&records);
        view->setModel(&filter);

        status = new QLabel(this);
        status->setObjectName(QStringLiteral("logStatus"));
        auto *footer = new QHBoxLayout;
        footer->addWidget(status, 1);
        footer->addWidget(latest);

        auto *layout = new QVBoxLayout(this);
        layout->addLayout(toolbar);
        layout->addWidget(view, 1);
        layout->addLayout(footer);

        auto applyFilter = [this] {
            changeRows([this] { filter.setQuery(search->text(), onlyErrors->isChecked()); });
        };
        connect(search, &QLineEdit::textChanged, this, applyFilter);
        connect(onlyErrors, &QCheckBox::toggled, this, applyFilter);
        connect(copy, &QPushButton::clicked, this, [this] { copyRows(); });
        connect(latest, &QPushButton::clicked, this, [this] {
            following = true;
            QScopedValueRollback<bool> update(changing, true);
            view->scrollToBottom();
            updateStatus();
        });
        connect(view->verticalScrollBar(), &QScrollBar::valueChanged, this, [this](int value) {
            if (!changing) {
                following = value == view->verticalScrollBar()->maximum();
                updateStatus();
            }
        });
        auto *findShortcut = new QShortcut(QKeySequence::Find, this);
        connect(findShortcut, &QShortcut::activated, this, [this] {
            search->setFocus();
            search->selectAll();
        });
        auto *copyShortcut = new QShortcut(QKeySequence::Copy, view);
        copyShortcut->setContext(Qt::WidgetWithChildrenShortcut);
        connect(copyShortcut, &QShortcut::activated, this, [this] { copyRows(); });

#ifdef Q_OS_WIN
        auto *poll = new QTimer(this);
        poll->setInterval(350);
        connect(poll, &QTimer::timeout, this, [this, file, offset = qint64(-1)]() mutable {
            QFile log(file);
            if (!log.open(QIODevice::ReadOnly))
                return;
            const qint64 end = log.size();
            if (end == offset)
                return;
            if (offset < 0 || end < offset) {
                // Bound the startup read even when a project has a long-running log.
                const qint64 start = qMax(qint64(0), end - 256 * 1024);
                if (!log.seek(start))
                    return;
                if (start)
                    log.readLine();
                auto recent = log.readAll();
                int lines = InitialLines;
                qsizetype begin = recent.size();
                while (begin > 0 && lines >= 0)
                    if (recent[--begin] == '\n')
                        lines--;
                if (begin > 0)
                    recent.remove(0, begin + 1);
                output.clear();
                consume(output, recent, false);
            } else {
                if (!log.seek(offset))
                    return;
                consume(output, log.readAll(), false);
            }
            offset = log.pos();
        });
        poll->start();
        updateStatus();
#else
        connect(&reader, &QProcess::readyReadStandardOutput, this, [this] {
            consume(output, reader.readAllStandardOutput(), false);
        });
        connect(&reader, &QProcess::readyReadStandardError, this, [this] {
            consume(diagnostics, reader.readAllStandardError(), true);
        });
        connect(&reader, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) {
                reading = false;
                changeRows([this] { addMessage(QStringLiteral("Ошибка запуска журнала: %1").arg(reader.errorString()),
                                               {}, true); });
            }
        });
        connect(&reader, qOverload<int,QProcess::ExitStatus>(&QProcess::finished), this,
                [this](int code, QProcess::ExitStatus exitStatus) {
            consume(output, reader.readAllStandardOutput() + '\n', false);
            consume(diagnostics, reader.readAllStandardError() + '\n', true);
            reading = false;
            if (code != 0 || exitStatus != QProcess::NormalExit)
                changeRows([this] { addMessage(QStringLiteral("Ошибка чтения журнала: процесс завершился."), {}, true); });
            updateStatus();
        });
        const QString count = QString::number(InitialLines);
        updateStatus();
        if (journal) {
            reader.start(QStringLiteral("journalctl"),
                {QStringLiteral("--user"), QStringLiteral("--unit"), unit, QStringLiteral("--lines"), count,
                 QStringLiteral("--follow"), QStringLiteral("--output=json"), QStringLiteral("--no-pager")});
        } else {
            reader.start(QStringLiteral("tail"),
                {QStringLiteral("-n"), count, QStringLiteral("-F"), QStringLiteral("--"), file});
        }
#endif
    }

    ~LogViewer() override
    {
        reader.disconnect(this);
        if (reader.state() != QProcess::NotRunning) {
            reader.terminate();
            if (!reader.waitForFinished(800)) {
                reader.kill();
                reader.waitForFinished();
            }
        }
    }

private:
    template<typename Update>
    void changeRows(Update operation)
    {
        const QPersistentModelIndex top = view->indexAt(QPoint(0, 0));
        QScopedValueRollback<bool> update(changing, true);
        operation();
        if (records.rowCount() > MaxRows)
            records.removeRows(0, records.rowCount() - MaxRows);
        view->doItemsLayout();
        if (following)
            view->scrollToBottom();
        else if (top.isValid())
            view->scrollTo(top, QAbstractItemView::PositionAtTop);
        updateStatus();
    }

    void consume(QByteArray &pending, const QByteArray &chunk, bool fromStderr)
    {
        pending += chunk;
        if (!pending.contains('\n') && pending.size() <= 1024 * 1024)
            return;
        changeRows([&] {
            qsizetype start = 0;
            for (qsizetype end; (end = pending.indexOf('\n', start)) >= 0; start = end + 1) {
                const QByteArray line = pending.mid(start, end - start);
                if (!line.isEmpty())
                    addLine(line, fromStderr);
            }
            pending.remove(0, start);
            if (pending.size() > 1024 * 1024) {
                addLine(pending, fromStderr);
                pending.clear();
            }
        });
    }

    void addLine(const QByteArray &line, bool fromStderr)
    {
        if (fromStderr) {
            addMessage(QString::fromUtf8(line), {}, fromStderr);
            return;
        }
        if (!journal) {
            const qsizetype separator = line.indexOf('\t');
            if (separator >= 0) {
                const auto timestamp = QDateTime::fromString(QString::fromLatin1(line.first(separator)), Qt::ISODate);
                if (timestamp.isValid()) {
                    addMessage(QString::fromUtf8(line.sliced(separator + 1)),
                               timestamp.toLocalTime().toString(TimeFormat), false);
                    return;
                }
            }
            addMessage(QString::fromUtf8(line), {}, false);
            return;
        }
        const auto document = QJsonDocument::fromJson(line);
        if (!document.isObject()) {
            addMessage(QString::fromUtf8(line), {}, false);
            return;
        }
        const QJsonObject entry = document.object();
        bool haveTime = false;
        auto microseconds = entry.value(QStringLiteral("__REALTIME_TIMESTAMP")).toString().toLongLong(&haveTime);
        QString time;
        if (haveTime)
            time = QDateTime::fromMSecsSinceEpoch(microseconds / 1000).toString(TimeFormat);
        bool havePriority = false;
        const int priority = entry.value(QStringLiteral("PRIORITY")).toString().toInt(&havePriority);
        addMessage(journalMessage(entry.value(QStringLiteral("MESSAGE"))), time, havePriority && priority <= 3);
    }

    void addMessage(const QString &message, const QString &time, bool priorityError)
    {
        static const QRegularExpression ansi(QStringLiteral("\\x1b\\[[0-?]*[ -/]*[@-~]"));
        static const QRegularExpression errorStart(
            QStringLiteral("^\\s*(?:error\\b|fatal\\b|ошибка\\b)|failed to|permission denied|no such file|не удалось|не запущен"),
            QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
        const QString date = time.isEmpty() ? QStringLiteral("—").leftJustified(TimeFormat.size()) : time;
        for (QString line : message.split(u'\n')) {
            line.remove(ansi);
            if (line.endsWith(u'\r'))
                line.chop(1);
            if (line.isEmpty()) {
                errorContext = false;
                continue;
            }
            const bool startsError = errorStart.match(line).hasMatch();
            const bool continuation = errorContext && (line.front().isSpace() ||
                line.startsWith(u'╷') || line.startsWith(u'╵') || line.startsWith(u'│'));
            errorContext = priorityError || startsError || continuation;
            auto *item = new QStandardItem(QStringLiteral("%1  %2  %3").arg(++lineNumber, 5).arg(date, line));
            item->setData(errorContext, ErrorRole);
            records.appendRow(item);
        }
    }

    void copyRows()
    {
        QModelIndexList indexes = view->selectionModel()->selectedIndexes();
        if (indexes.isEmpty()) {
            for (int row = 0; row < filter.rowCount(); ++row)
                indexes.append(filter.index(row, 0));
        }
        std::sort(indexes.begin(), indexes.end(), [](const auto &a, const auto &b) { return a.row() < b.row(); });
        QStringList lines;
        for (const auto &index : indexes)
            lines.append(index.data().toString());
        if (!lines.isEmpty())
            QApplication::clipboard()->setText(lines.join(u'\n'));
    }

    void updateStatus()
    {
        const auto count = filter.rowCount();
        QString label = QStringLiteral("Строк: %1").arg(count);
        if (count != records.rowCount())
            label += QStringLiteral(" из %1").arg(records.rowCount());
        if (!reading)
            label += QStringLiteral("  ·  Чтение завершено");
        else if (!following)
            label += QStringLiteral("  ·  Прокрутка на паузе");
        status->setText(label);
        latest->setEnabled(!following && count > 0);
        copy->setEnabled(count > 0);
    }

    const bool journal;
    qint64 lineNumber = 0;
    bool following = true, changing = false, reading = true, errorContext = false;
    QByteArray output, diagnostics;
    QStandardItemModel records;
    LogFilter filter;
    QProcess reader;
    QListView *view;
    QLineEdit *search;
    QCheckBox *onlyErrors;
    QPushButton *copy, *latest;
    QLabel *status;
};
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setWindowIcon(QIcon(QCoreApplication::applicationDirPath() + QStringLiteral("/icons/icon.svg")));
    QCoreApplication::setApplicationName(QStringLiteral("Swatch"));
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Журнал проекта Swatch"));
    parser.addHelpOption();
    const QCommandLineOption title(QStringLiteral("project"), QStringLiteral("Имя проекта"), QStringLiteral("имя"));
    const QCommandLineOption unit(QStringLiteral("unit"), QStringLiteral("Служба systemd"), QStringLiteral("служба"));
    const QCommandLineOption file(QStringLiteral("file"), QStringLiteral("Текстовый журнал"), QStringLiteral("путь"));
    parser.addOptions({title, unit, file});
    parser.process(app);
    if (parser.value(unit).isEmpty() == parser.value(file).isEmpty())
        parser.showHelp(2);

    LogViewer viewer(parser.value(title), parser.value(unit), parser.value(file));
    viewer.show();
    return app.exec();
}
