#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCommandLineParser>
#include <QDateTime>
#include <QCryptographicHash>
#include <QMessageBox>
#include <QSettings>
#include <QSet>
#include <QEvent>
#include <QDir>
#include <QFileInfo>
#include <QLocale>
#include <QFontDatabase>
#include <QFile>
#include <QTimer>
#include <QHBoxLayout>
#include <QIcon>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QLockFile>
#include <QListView>
#include <QProcess>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QShortcut>
#include <QSortFilterProxyModel>
#include <QStandardItemModel>
#include <QVBoxLayout>

#include <algorithm>
#include "breeze_icons.h"
#include "settings_json.h"
#include "project_log.h"
#include "php_log.h"
#include "log_file_reader.h"

namespace {
constexpr int ErrorRole = Qt::UserRole + 1;
constexpr int DetailsRole = Qt::UserRole + 2;
constexpr int DiagnosticRole = Qt::UserRole + 3;
constexpr int RecordIdRole = Qt::UserRole + 4;
enum class Level { Plain, Ok, Error, Warning, Notice, Info };
constexpr int InitialLines = 100;
swatch::LogLimits readLimits(const QString &path)
{
    QFile file(path);
    if (path.isEmpty() || !file.open(QIODevice::ReadOnly))
        return {};
    return swatch::LogLimits::from(swatch::parseConfig(file.readAll()).get());
}
constexpr int LineNumberWidth = 5;
const QString TimeFormat = QStringLiteral("yyyy-MM-dd HH:mm:ss");

Level messageLevel(const QString &line)
{
    static const QRegularExpression level(
        QStringLiteral(R"(^\s*(?:PHP\s+)?(ok|(?:parse|fatal|recoverable\s+fatal|user)\s+error|error|fatal|warning|notice|deprecated|strict\s+standards|info|ошибка|предупреждение)\b)"),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
    const QString word = level.match(line).captured(1).toLower();
    if (word.isEmpty())
        return Level::Plain;
    if (word == "ok")
        return Level::Ok;
    if (word == "warning" || word == "deprecated" || word == "предупреждение")
        return Level::Warning;
    if (word == "notice" || word.startsWith("strict"))
        return Level::Notice;
    return word == "info" ? Level::Info : Level::Error;
}

QString phpLogPath(const QString &configPath)
{
    if (configPath.isEmpty())
        return {};
    QFile config(configPath);
    if (!config.open(QIODevice::ReadOnly))
        return {};
    const auto json = swatch::parseConfig(config.readAll());
    const QString log = swatch::stringValue(swatch::member(json.get(), "phpErrorLog"));
    if (log.isEmpty())
        return {};
    const QString root = swatch::stringValue(swatch::member(json.get(), "projectRoot"), ".");
    const QDir configDir = QFileInfo(configPath).absoluteDir();
    const QDir projectDir(configDir.absoluteFilePath(QDir::fromNativeSeparators(root)));
    return QDir::cleanPath(projectDir.absoluteFilePath(QDir::fromNativeSeparators(log)));
}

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
    LogViewer(const QString &project, const QString &unit, const QString &file, const QString &phpFile = {},
              bool managedFile = false, int rows = 5000)
        : maxRows(rows), journal(!unit.isEmpty()), logFile(file), phpFile(phpFile), managedFile(managedFile),
          stateGroup(QString::fromLatin1(QCryptographicHash::hash(
              (journal ? "journal:" + unit : "file:" + QFileInfo(file).absoluteFilePath()).toUtf8(),
              QCryptographicHash::Sha256).toHex())),
          phpId("p" + QString::fromLatin1(QCryptographicHash::hash(phpFile.toUtf8(), QCryptographicHash::Sha256).toHex()))
    {
        setWindowTitle(QStringLiteral("Журнал проекта — %1").arg(project));
        resize(920, 530);
        setMinimumSize(600, 330);
        QSettings state(QSettings::IniFormat, QSettings::UserScope, "Swatch", "LogViewer");
        state.beginGroup(stateGroup);
        const auto saved = state.value("removed").toStringList();
        removed = QSet<QString>(saved.begin(), saved.end());
        journalCutoff = state.value("journalCutoff").toLongLong();
        fileReader.reset(LogFilePosition::load(state.value("fileCutoff").toMap()));
        if (state.value("phpFile").toString() == phpFile)
            phpReader.reset(LogFilePosition::load(state.value("phpCutoff").toMap()));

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

        selectAll = new QPushButton(QStringLiteral("Выбрать все"), this);
        selectAll->setObjectName("logSelectAll");
        removeSelected = new QPushButton(QStringLiteral("Удалить отмеченные"), this);
        removeSelected->setObjectName("logRemoveSelected");
        clear = new QPushButton(QStringLiteral("Очистить журнал"), this);
        clear->setObjectName("logClear");
        auto *actions = new QHBoxLayout;
        actions->addWidget(selectAll);
        actions->addWidget(removeSelected);
        actions->addStretch();
        actions->addWidget(clear);

        auto *layout = new QVBoxLayout(this);
        layout->addLayout(toolbar);
        layout->addWidget(view, 3);
        layout->addLayout(actions);
        detailPane = new QWidget(this);
        auto *detailLayout = new QVBoxLayout(detailPane);
        detailLayout->setContentsMargins(0, 0, 0, 0);
        auto *detailHeader = new QHBoxLayout;
        detailIcon = new QLabel;
        detailHeader->addWidget(detailIcon);
        detailHeader->addWidget(new QLabel(QStringLiteral("Подробности записи")), 1);
        hideDetails = new QPushButton(QStringLiteral("Скрыть"));
        hideDetails->setObjectName(QStringLiteral("logHideDetails"));
        detailHeader->addWidget(hideDetails);
        detailLayout->addLayout(detailHeader);
        details = new QPlainTextEdit;
        details->setObjectName(QStringLiteral("logDetails"));
        details->setReadOnly(true);
        details->setFont(view->font());
        detailLayout->addWidget(details);
        layout->addWidget(detailPane, 2);
        detailPane->hide();
        layout->addLayout(footer);
        connect(hideDetails, &QPushButton::clicked, detailPane, &QWidget::hide);
        connect(selectAll, &QPushButton::clicked, this, [this] { toggleSelection(); });
        connect(removeSelected, &QPushButton::clicked, this, [this] { deleteSelection(); });
        connect(clear, &QPushButton::clicked, this, [this] { clearLog(); });
        connect(&records, &QStandardItemModel::dataChanged, this,
            [this](const QModelIndex &, const QModelIndex &, const QList<int> &roles) {
                if (roles.contains(Qt::CheckStateRole) && !changing)
                    updateStatus();
            });
        connect(view, &QListView::clicked, this, [this](const QModelIndex &index) { showDetails(index); });
        connect(view, &QListView::activated, this, [this](const QModelIndex &index) { showDetails(index); });
        if (!logFile.isEmpty() || !phpFile.isEmpty()) {
            auto *poll = new QTimer(this);
            poll->setInterval(400);
            connect(poll, &QTimer::timeout, this, [this] { pollFiles(); });
            poll->start();
        }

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

        updateIcons();
        updateStatus();
        if (!journal)
            return;
#ifndef Q_OS_WIN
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
        reader.start(QStringLiteral("journalctl"),
            {QStringLiteral("--user"), QStringLiteral("--unit"), unit, QStringLiteral("--lines"),
             QString::number(InitialLines), QStringLiteral("--follow"), QStringLiteral("--output=json"),
             QStringLiteral("--no-pager")});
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

protected:
    void changeEvent(QEvent *event) override
    {
        QWidget::changeEvent(event);
        if (event->type() == QEvent::PaletteChange && hideDetails)
            updateIcons();
    }

private:
    void updateIcons()
    {
        copy->setIcon(swatch::breezeIcon("edit-copy"));
        latest->setIcon(swatch::breezeIcon("go-bottom"));
        selectAll->setIcon(swatch::breezeIcon(checkedRows() ? "edit-select-none" : "edit-select-all"));
        removeSelected->setIcon(swatch::breezeIcon("edit-delete"));
        clear->setIcon(swatch::breezeIcon("edit-clear-history"));
        hideDetails->setIcon(swatch::breezeIcon("window-close"));
        detailIcon->setPixmap(swatch::breezeIcon("document-properties").pixmap(16, 16));
    }

    template<typename Update>
    void changeRows(Update operation)
    {
        const QPersistentModelIndex top = view->indexAt(QPoint(0, 0));
        QScopedValueRollback<bool> update(changing, true);
        operation();
        finishRows(top);
    }

    void finishRows(const QPersistentModelIndex &top)
    {
        if (records.rowCount() > maxRows)
            records.removeRows(0, records.rowCount() - maxRows);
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
        recordKey.clear();
        recordPart = 0;
        if (fromStderr) {
            addMessage(QString::fromUtf8(line), {}, fromStderr);
            return;
        }
        const auto document = QJsonDocument::fromJson(line);
        if (!document.isObject()) {
            addMessage(QString::fromUtf8(line), {}, false);
            return;
        }
        const QJsonObject entry = document.object();
        recordKey = entry.value(QStringLiteral("__CURSOR")).toString();
        bool haveTime = false;
        auto microseconds = entry.value(QStringLiteral("__REALTIME_TIMESTAMP")).toString().toLongLong(&haveTime);
        QString time;
        if (haveTime && microseconds <= journalCutoff) {
            recordKey.clear();
            return;
        }
        if (haveTime)
            time = QDateTime::fromMSecsSinceEpoch(microseconds / 1000).toString(TimeFormat);
        bool havePriority = false;
        const int priority = entry.value(QStringLiteral("PRIORITY")).toString().toInt(&havePriority);
        addMessage(journalMessage(entry.value(QStringLiteral("MESSAGE"))), time, havePriority && priority <= 3);
        recordKey.clear();
    }

    void showDetails(const QModelIndex &index)
    {
        selectedRecord = filter.mapToSource(index);
        const auto related = selectedRecord.data(DiagnosticRole).value<QPersistentModelIndex>();
        selectedDetails = related.isValid() ? related : selectedRecord;
        if (!selectedDetails.isValid())
            return;
        details->setPlainText(detailText());
        detailPane->show();
    }

    QString detailText() const
    {
        const auto text = selectedDetails.data(DetailsRole).toString();
        if (selectedRecord != selectedDetails)
            return selectedRecord.data().toString() + "\n\n" + text;
        return text;
    }

    QPersistentModelIndex addRecord(const QString &line, const QString &time, Level level, const QString &detail,
                                    const QPersistentModelIndex &related = {})
    {
        const QString id = recordKey.isEmpty() ? QString() : recordKey + '/' + QString::number(recordPart++);
        if (removed.contains(id))
            return {};
        const QString date = time.isEmpty() ? QStringLiteral("—").leftJustified(TimeFormat.size()) : time;
        auto *item = new QStandardItem(
            QStringLiteral("%1  %2  %3").arg(++lineNumber, LineNumberWidth).arg(date, line));
        item->setCheckable(true);
        item->setData(id, RecordIdRole);
        item->setData(level == Level::Error, ErrorRole);
        item->setData(detail, DetailsRole);
        if (related.isValid())
            item->setData(QVariant::fromValue(related), DiagnosticRole);
        const bool dark = palette().color(QPalette::Base).lightness() < 128;
        switch (level) {
        case Level::Ok: item->setForeground(QColor(dark ? "#74cf86" : "#206638")); break;
        case Level::Error: item->setForeground(QColor(dark ? "#ff8c8c" : "#a31818")); break;
        case Level::Warning: item->setForeground(QColor(dark ? "#ffc36e" : "#89510b")); break;
        case Level::Notice: item->setForeground(QColor(dark ? "#c6aaff" : "#6440a4")); break;
        case Level::Info: item->setForeground(QColor(dark ? "#8ecfff" : "#155e88")); break;
        case Level::Plain: break;
        }
        records.appendRow(item);
        return QPersistentModelIndex(item->index());
    }

    void appendDetails(const QPersistentModelIndex &index, const QString &line)
    {
        QString text = index.data(DetailsRole).toString();
        if (text.size() >= 256 * 1024)
            return;
        text += '\n' + line;
        records.setData(index, text, DetailsRole);
        if (selectedDetails == index && detailPane->isVisible()) {
            const auto scrollbar = details->verticalScrollBar();
            int scroll = scrollbar->value();
            details->setPlainText(detailText());
            scrollbar->setValue(scroll);
        }
    }

    void addMessage(const QString &message, const QString &time, bool priorityError)
    {
        static const QRegularExpression ansi(QStringLiteral("\\x1b\\[[0-?]*[ -/]*[@-~]"));
        static const QRegularExpression fallbackError(
            QStringLiteral("failed to|permission denied|no such file|не удалось|не запущен"),
            QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression sassSourceLine(QStringLiteral(
            R"(^\d+\s*│|^\S.*\.s[ac]ss\s+\d+:\d+\s|^More info(?: and automated migrator)?:)"));
        for (QString line : message.split(u'\n')) {
            line.remove(ansi);
            if (line.endsWith(u'\r'))
                line.chop(1);
            if (line.isEmpty())
                continue;
            if (line == "Сборка SCSS…") {
                buildError = QPersistentModelIndex();
                buildWarning = QPersistentModelIndex();
            }
            Level level = messageLevel(line);
            const bool continuation = diagnostic.isValid() && (line.front().isSpace() ||
                line.startsWith(u'╷') || line.startsWith(u'╵') || line.startsWith(u'│') ||
                sassSourceLine.match(line).hasMatch());
            if (level == Level::Plain && continuation) {
                appendDetails(diagnostic, line);
                addRecord(line, time, diagnosticLevel, line, diagnostic);
                continue;
            }
            if (level == Level::Plain && (priorityError || fallbackError.match(line).hasMatch()))
                level = Level::Error;
            QPersistentModelIndex related;
            if (line.startsWith("Error: Сборка SCSS") || line.startsWith("Ошибка сборки:"))
                related = buildError;
            else if (line.startsWith("Warning: Сборка SCSS"))
                related = buildWarning;
            const auto record = addRecord(line, time, level, line, related);
            const bool isDiagnostic = level == Level::Error || level == Level::Warning || level == Level::Notice;
            diagnostic = isDiagnostic && !related.isValid() ? record : QPersistentModelIndex();
            diagnosticLevel = level;
            if (diagnostic.isValid() && !line.startsWith("Ошибка сборки:") && !line.contains(": Сборка SCSS")) {
                if (level == Level::Error)
                    buildError = record;
                else if (level == Level::Warning)
                    buildWarning = record;
            }
        }
    }

    void startFileRecord(char source, qint64 offset, const QByteArray &line)
    {
        recordPart = 0;
        recordKey = (source == 'p' ? phpId : QStringLiteral("l")) + QString::number(offset) + '/' +
            QString::fromLatin1(QCryptographicHash::hash(line, QCryptographicHash::Sha256).toHex());
    }

    void pollFiles()
    {
        const QPersistentModelIndex top = view->indexAt(QPoint(0, 0));
        QScopedValueRollback<bool> update(changing, true);
        const auto number = lineNumber;
        if (!logFile.isEmpty())
            fileReader.poll(logFile, InitialLines, [this](const QByteArray &line, qint64 offset) {
                if (line.trimmed().isEmpty())
                    return;
#ifdef Q_OS_LINUX
                // Older tray launches appended raw KDE warnings to the project file.
                // Leave timestamped diagnostics and PHP/systemd records untouched.
                if (line == "kf.i18n: Trying to convert empty KLocalizedString to QString.")
                    return;
#endif
                startFileRecord('l', offset, line);
                const qsizetype separator = line.indexOf('\t');
                const auto time = separator < 0 ? QDateTime() :
                    QDateTime::fromString(QString::fromLatin1(line.first(separator)), Qt::ISODate);
                addMessage(QString::fromUtf8(time.isValid() ? line.sliced(separator + 1) : line),
                           time.toLocalTime().toString(TimeFormat), false);
                recordKey.clear();
            }, [this] { resetDiagnostics(); });
        if (!phpFile.isEmpty())
            phpReader.poll(phpFile, 0, [this](const QByteArray &line, qint64 offset) {
                startFileRecord('p', offset, line);
                addPhpLine(QString::fromUtf8(line));
                recordKey.clear();
            }, [this] { phpDiagnostic = QPersistentModelIndex(); });
        if (lineNumber != number)
            finishRows(top);
    }

    void addPhpLine(QString raw)
    {
        if (raw.endsWith(u'\r'))
            raw.chop(1);
        if (raw.isEmpty())
            return;
        static const QRegularExpression timestamp(QStringLiteral(R"(^\[([^\]]+)\]\s*(.*)$)"));
        static const QRegularExpression stackLine(QStringLiteral(
            R"(^\s*(?:PHP\s+)?(?:Stack trace:|#\d+\b|\d+\.\s|thrown in\b|[{}]\s*$))"),
            QRegularExpression::CaseInsensitiveOption);
        const auto match = timestamp.match(raw);
        const QString line = match.hasMatch() ? match.captured(2) : raw;
        if (phpDiagnostic.isValid() && stackLine.match(line).hasMatch()) {
            appendDetails(phpDiagnostic, raw);
            return;
        }
        QDateTime parsed;
        QString message = line;
        if (nginx_log_level(raw.toUtf8().constData())) {
            parsed = QDateTime::fromString(raw.left(19), "yyyy/MM/dd HH:mm:ss");
            message = raw.mid(20);
        } else {
            parsed = QLocale::c().toDateTime(match.captured(1), "dd-MMM-yyyy HH:mm:ss t");
        }
        const auto time = parsed.isValid() ? parsed.toLocalTime().toString(TimeFormat) : QString();
        Level level = Level::Info;
        switch (php_log_severity(raw.toUtf8().constData())) {
        case PHP_LOG_ERROR: level = Level::Error; break;
        case PHP_LOG_WARNING: level = Level::Warning; break;
        case PHP_LOG_NOTICE: level = Level::Notice; break;
        case PHP_LOG_UNKNOWN:
        case PHP_LOG_INFO: break;
        }
        const auto record = addRecord(message.startsWith("PHP ") ? message : "PHP: " + message, time, level, raw);
        phpDiagnostic = level == Level::Info ? QPersistentModelIndex() : record;
    }

    int checkedRows() const
    {
        int checked = 0;
        for (int row = 0; row < records.rowCount(); ++row)
            checked += records.item(row)->checkState() == Qt::Checked;
        return checked;
    }

    void toggleSelection()
    {
        QScopedValueRollback<bool> update(changing, true);
        if (checkedRows()) {
            for (int row = 0; row < records.rowCount(); ++row)
                records.item(row)->setCheckState(Qt::Unchecked);
        } else {
            for (int row = 0; row < filter.rowCount(); ++row)
                filter.setData(filter.index(row, 0), Qt::Checked, Qt::CheckStateRole);
        }
        updateStatus();
    }

    QString stateLockPath(const QSettings &state) const
    {
        return QFileInfo(state.fileName()).absoluteDir().filePath(stateGroup + ".lock");
    }

    bool lockState(QLockFile &lock, const QSettings &state)
    {
        const auto directory = QFileInfo(state.fileName()).absolutePath();
        if (QDir().mkpath(directory) && lock.tryLock(1000))
            return true;
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Не удалось заблокировать файл состояния журнала."));
        return false;
    }

    bool saveState(QSettings &state)
    {
        state.sync();
        if (state.status() == QSettings::NoError)
            return true;
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Не удалось сохранить состояние журнала."));
        return false;
    }

    void deleteSelection()
    {
        const int count = checkedRows();
        if (!count)
            return;
        if (QMessageBox::question(this, windowTitle(),
                QStringLiteral("Удалить отмеченные записи (%1), включая скрытые фильтром?").arg(count),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
            return;

        QSettings state(QSettings::IniFormat, QSettings::UserScope, "Swatch", "LogViewer");
        QLockFile lock(stateLockPath(state));
        if (!lockState(lock, state))
            return;
        state.sync();
        state.beginGroup(stateGroup);
        const auto saved = state.value("removed").toStringList();
        QSet<QString> updated(saved.begin(), saved.end());
        for (int row = 0; row < records.rowCount(); ++row) {
            const auto *item = records.item(row);
            const auto id = item->data(RecordIdRole).toString();
            if (item->checkState() == Qt::Checked && !id.isEmpty())
                updated.insert(id);
        }
        state.setValue("removed", QStringList(updated.begin(), updated.end()));
        if (!saveState(state))
            return;
        removed = std::move(updated);
        changeRows([this] {
            for (int row = records.rowCount() - 1; row >= 0; --row) {
                const auto *item = records.item(row);
                if (item->checkState() == Qt::Checked || removed.contains(item->data(RecordIdRole).toString()))
                    records.removeRow(row);
            }
            lineNumber = records.rowCount();
            for (int row = 0; row < records.rowCount(); ++row) {
                auto *item = records.item(row);
                const auto text = item->text();
                const auto separator = text.indexOf(QStringLiteral("  "), LineNumberWidth);
                item->setText(QStringLiteral("%1").arg(row + 1, LineNumberWidth) + text.sliced(separator));
            }
            if (!selectedRecord.isValid() || !selectedDetails.isValid())
                detailPane->hide();
            else if (detailPane->isVisible() && selectedRecord != selectedDetails) {
                auto *scrollbar = details->verticalScrollBar();
                const auto scroll = scrollbar->value();
                details->setPlainText(detailText());
                scrollbar->setValue(scroll);
            }
        });
    }

    void resetDiagnostics()
    {
        diagnostic = QPersistentModelIndex();
        buildError = QPersistentModelIndex();
        buildWarning = QPersistentModelIndex();
    }

    void clearLog()
    {
        const bool truncate = managedFile && !journal &&
            QFileInfo(logFile).absoluteFilePath() != QFileInfo(phpFile).absoluteFilePath();
        const auto question = truncate ?
            QStringLiteral("Очистить журнал проекта целиком, включая записи за пределами списка? "
                           "Файл истории Swatch и его архивы будут очищены.") :
            QStringLiteral("Убрать из журнала Swatch все накопленные записи этого проекта?");
        if (QMessageBox::question(this, windowTitle(), question, QMessageBox::Yes | QMessageBox::No,
                                  QMessageBox::No) != QMessageBox::Yes)
            return;

        QSettings state(QSettings::IniFormat, QSettings::UserScope, "Swatch", "LogViewer");
        QLockFile lock(stateLockPath(state));
        if (!lockState(lock, state))
            return;
        const auto time = QDateTime::currentMSecsSinceEpoch() * 1000;
        const auto phpPosition = LogFileReader::end(phpFile);
        const auto filePosition = truncate ? LogFilePosition{} : LogFileReader::end(logFile);
        if (truncate) {
            const QFileInfo info(logFile);
            QFile file(logFile);
            QLockFile writer(logFile + ".write.lock");
            if (!writer.tryLock(1000) || info.isSymLink() || !swatch::rotateLog(logFile, 0, false) ||
                (info.exists() && (!info.isFile() ||
                !file.open(QIODevice::ReadWrite) || !file.resize(0)))) {
                QMessageBox::warning(this, windowTitle(), QStringLiteral("Не удалось очистить файл журнала."));
                return;
            }
        }
        state.beginGroup(stateGroup);
        state.setValue("journalCutoff", time);
        state.setValue("phpFile", phpFile);
        state.setValue("phpCutoff", phpPosition.save());
        state.setValue("fileCutoff", filePosition.save());
        state.remove("removed");
        const bool saved = saveState(state);
        if (!saved && !truncate)
            return;

        journalCutoff = time;
        removed.clear();
        fileReader.reset(filePosition);
        phpReader.reset(phpPosition);
        resetDiagnostics();
        phpDiagnostic = QPersistentModelIndex();
        detailPane->hide();
        changeRows([this] {
            records.removeRows(0, records.rowCount());
            lineNumber = 0;
        });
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
        const auto checked = checkedRows();
        if (checked)
            label += QStringLiteral("  ·  Отмечено: %1").arg(checked);
        status->setText(label);
        const auto selectionAction = checked ? QStringLiteral("Отменить выбор") : QStringLiteral("Выбрать все");
        if (selectAll->text() != selectionAction) {
            selectAll->setText(selectionAction);
            selectAll->setIcon(swatch::breezeIcon(checked ? "edit-select-none" : "edit-select-all"));
        }
        selectAll->setToolTip(checked ? QStringLiteral("Снять все отметки, включая скрытые фильтром") :
                                       QStringLiteral("Отметить все записи, видимые с текущим фильтром"));
        selectAll->setEnabled(checked || count);
        removeSelected->setEnabled(checked > 0);
        latest->setEnabled(!following && count > 0);
        copy->setEnabled(count > 0);
    }

    const int maxRows;
    const bool journal;
    qint64 lineNumber = 0;
    bool following = true, changing = false, reading = true;
    const QString logFile, phpFile;
    const bool managedFile;
    const QString stateGroup, phpId;
    qint64 journalCutoff = 0;
    QSet<QString> removed;
    QString recordKey;
    int recordPart = 0;
    LogFileReader fileReader, phpReader;
    QPersistentModelIndex diagnostic, buildError, buildWarning, phpDiagnostic, selectedRecord, selectedDetails;
    Level diagnosticLevel = Level::Plain;
    QByteArray output, diagnostics;
    QStandardItemModel records;
    LogFilter filter;
    QProcess reader;
    QListView *view;
    QWidget *detailPane;
    QPlainTextEdit *details;
    QLineEdit *search;
    QCheckBox *onlyErrors;
    QPushButton *copy, *latest, *selectAll, *removeSelected, *clear;
    QPushButton *hideDetails = nullptr;
    QLabel *status, *detailIcon;
};
}

#ifdef Q_OS_LINUX
#include <csignal>
#include <unistd.h>

// Preserve console output even when the log cannot be written or stdout closes.
static int mirrorOutput(const QString &path, const QString &config)
{
    std::signal(SIGINT, SIG_IGN);
    std::signal(SIGPIPE, SIG_IGN);
    const auto limits = readLimits(config);
    QByteArray pending;
    bool warned = false;
    char buffer[16384];
    for (;;) {
        const auto count = read(STDIN_FILENO, buffer, sizeof buffer);
        if (count < 0 && errno == EINTR)
            continue;
        if (count > 0) {
            fwrite(buffer, 1, count, stdout);
            fflush(stdout);
            pending.append(buffer, count);
        }
        auto length = pending.lastIndexOf('\n') + 1;
        if (count <= 0 || pending.size() >= 1024 * 1024)
            length = pending.size();
        if (length && !swatch::appendLog(path, pending.first(length), limits) && !warned) {
            fputs("Swatch: не удалось записать журнал проекта.\n", stderr);
            warned = true;
        }
        pending.remove(0, length);
        if (count <= 0)
            return count < 0 ? 1 : 0;
    }
}
#endif

int main(int argc, char **argv)
{
#ifdef Q_OS_LINUX
    if (argc == 4 && QByteArray(argv[1]) == "--mirror") {
        QCoreApplication app(argc, argv);
        return mirrorOutput(QFile::decodeName(argv[2]), QFile::decodeName(argv[3]));
    }
#endif
#ifdef Q_OS_WIN
    QApplication app(argc, argv);
    const QStringList arguments = app.arguments();
#else
    // KDE interprets --config as an INI file. Keep legacy Swatch arguments out of Qt.
    QStringList arguments;
    for (int i = 0; i < argc; ++i)
        arguments << QFile::decodeName(argv[i]);
    int qtArgc = 1;
    char *qtArgs[] = {argv[0], nullptr};
    QApplication app(qtArgc, qtArgs);
#endif
    const auto iconPath = QCoreApplication::applicationDirPath() + QStringLiteral("/icons/swatch-log");
    const bool svgSupported = QImageReader::supportedImageFormats().contains("svg");
    app.setWindowIcon(QIcon(iconPath + (svgSupported ? ".svg" : ".png")));
    QCoreApplication::setApplicationName(QStringLiteral("Swatch"));
    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Журнал проекта Swatch"));
    parser.addHelpOption();
    const QCommandLineOption title(QStringLiteral("project"), QStringLiteral("Имя проекта"), QStringLiteral("имя"));
    const QCommandLineOption unit(QStringLiteral("unit"), QStringLiteral("Служба systemd"), QStringLiteral("служба"));
    const QCommandLineOption file(QStringLiteral("file"), QStringLiteral("Текстовый журнал"), QStringLiteral("путь"));
    const QCommandLineOption config(QStringList{QStringLiteral("project-config"), QStringLiteral("config")}, QStringLiteral("Настройки проекта"), QStringLiteral("путь"));
    const QCommandLineOption managed(QStringLiteral("managed-file"), QStringLiteral("Собственный журнал проекта Swatch"));
    parser.addOptions({title, unit, file, config, managed});
    parser.process(arguments);
    if (parser.value(unit).isEmpty() && parser.value(file).isEmpty())
        parser.showHelp(2);

    LogViewer viewer(parser.value(title), parser.value(unit), parser.value(file), phpLogPath(parser.value(config)), parser.isSet(managed), readLimits(parser.value(config)).rows);
    viewer.show();
    return app.exec();
}
