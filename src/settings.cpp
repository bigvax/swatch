#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHeaderView>
#include <QIcon>
#include <QImageReader>
#include <QLabel>
#include <QLineEdit>
#include <QLockFile>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QSaveFile>
#include <QResizeEvent>
#include <QScrollArea>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryFile>
#include <QUrl>

#include <json-c/json.h>
#include <memory>
#ifdef Q_OS_WIN
#include <fcntl.h>
#include <io.h>
#endif

#include "settings_protocol.h"
#include "settings_json.h"

namespace {

using namespace swatch;

QString settingsIconPath(const QString &name)
{
    const QPalette palette = QApplication::palette();
    const bool dark = qGray(palette.color(QPalette::Window).rgb()) < qGray(palette.color(QPalette::WindowText).rgb());
    const QString base = QCoreApplication::applicationDirPath() + "/icons/settings/"
        + (dark ? "dark/" : "light/") + name;
    static const bool svgSupported = QImageReader::supportedImageFormats().contains("svg");
    return base + (svgSupported ? ".svg" : ".png");
}

QIcon settingsIcon(const QString &name)
{
    return QIcon(settingsIconPath(name));
}

json_object *jsonString(const QString &value)
{
    const QByteArray bytes = value.toUtf8();
    return json_object_new_string_len(bytes.constData(), bytes.size());
}

QString listText(json_object *array)
{
    if (!json_object_is_type(array, json_type_array))
        return {};
    QStringList lines;
    for (size_t i = 0; i < json_object_array_length(array); ++i)
        lines.append(stringValue(json_object_array_get_idx(array, i)));
    return lines.join('\n');
}

json_object *jsonList(const QPlainTextEdit *field)
{
    auto *array = json_object_new_array();
    for (const QString &line : field->toPlainText().split('\n', Qt::SkipEmptyParts))
        json_object_array_add(array, jsonString(line));
    return array;
}

QLabel *browserLink()
{
    auto *label = new QLabel;
    label->setTextFormat(Qt::RichText);
    label->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    label->setMinimumWidth(1);
    label->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    label->setTextInteractionFlags(Qt::TextBrowserInteraction);
    label->setOpenExternalLinks(true);
    return label;
}

void setBrowserLink(QLabel *label, const QUrl &url, const QString &iconName)
{
    const QUrl icon = QUrl::fromLocalFile(settingsIconPath(iconName));
    label->setText(url.isEmpty() ? QStringLiteral("—")
        : QStringLiteral("<a href=\"%1\">%2&nbsp;<img src=\"%3\" width=\"14\" height=\"14\"></a>")
            .arg(url.toString(QUrl::FullyEncoded).toHtmlEscaped(), url.toDisplayString().toHtmlEscaped(),
                 icon.toString(QUrl::FullyEncoded).toHtmlEscaped()));
}

class SettingsPage : public QScrollArea
{
public:
    explicit SettingsPage(bool fillHeight)
        : baseSpacing(fillHeight ? 10 : 8), extraSpacing(fillHeight ? 6 : 4)
    {
        setFrameShape(QFrame::NoFrame);
        setWidgetResizable(true);
        auto *contents = new QWidget;
        auto *layout = new QVBoxLayout(contents);
        form = new QFormLayout;
        form->setRowWrapPolicy(QFormLayout::WrapLongRows);
        form->setVerticalSpacing(baseSpacing);
        layout->addLayout(form);
        if (!fillHeight)
            layout->addStretch(1);
        setWidget(contents);
    }

    QFormLayout *form;

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        form->setVerticalSpacing(baseSpacing);
        const int freeHeight = event->size().height() - widget()->sizeHint().height();
        form->setVerticalSpacing(baseSpacing + qBound(0, freeHeight / 32, extraSpacing));
        QScrollArea::resizeEvent(event);
    }

private:
    const int baseSpacing;
    const int extraSpacing;
};

QByteArray readSettingsFile(const QString &path, QString &error)
{
    QFile file(path);
    if (file.open(QIODevice::ReadOnly)) {
        const QByteArray bytes = file.readAll();
        if (file.error() == QFileDevice::NoError)
            return bytes;
    }
    error = file.errorString();
    return {};
}

#ifdef Q_OS_WIN
// Some shared directories permit writing to an existing file but not replacing it.
bool writeExistingSettings(const QString &path, const QByteArray &original, const QByteArray &bytes, QString &error)
{
    const QString filename = QDir::toNativeSeparators(path);
    HANDLE handle = CreateFileW(reinterpret_cast<LPCWSTR>(filename.utf16()), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        error = QStringLiteral("Не удалось открыть существующий файл для записи (код Windows %1).").arg(GetLastError());
        return false;
    }
    const int descriptor = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDWR | _O_BINARY);
    if (descriptor < 0) {
        CloseHandle(handle);
        error = "Не удалось получить доступ к открытому файлу настроек.";
        return false;
    }
    QFile file;
    if (!file.open(descriptor, QIODevice::ReadWrite | QIODevice::Unbuffered, QFileDevice::AutoCloseHandle)) {
        _close(descriptor);
        error = file.errorString();
        return false;
    }
    if (file.readAll() != original || file.error() != QFileDevice::NoError) {
        error = "Файл изменился или его не удалось прочитать. Открой настройки заново.";
        return false;
    }

    const QString folder = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/backups";
    QTemporaryFile backup(QDir(folder).filePath("swatch-XXXXXX.json"));
    if (!QDir().mkpath(folder) || !backup.open() || backup.write(original) != original.size() || !backup.flush()) {
        error = "Не удалось сохранить резервную копию настроек в " + QDir::toNativeSeparators(folder);
        return false;
    }
    backup.setAutoRemove(false);
    backup.close();

    const auto overwrite = [&](const QByteArray &content) {
        return file.seek(0) && file.write(content) == content.size()
            && file.resize(content.size()) && file.flush() && FlushFileBuffers(handle);
    };
    if (overwrite(bytes))
        return true;
    overwrite(original);
    error = "Не удалось записать настройки. Резервная копия: " + QDir::toNativeSeparators(backup.fileName());
    return false;
}
#endif

bool runSettingsCommand(const QStringList &args, const QString &fallback, QString &error)
{
    QProcess validator;
    hideConsoleWindow(validator);
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("SWATCH_SERVICE_PROJECT", fallback);
    validator.setProcessEnvironment(environment);
    validator.start(applicationFile("swatch"), args);
    if (!validator.waitForFinished(5000)) {
        if (validator.state() != QProcess::NotRunning) {
            validator.kill();
            validator.waitForFinished();
        }
        error = "Не удалось проверить настройки Swatch.";
        return false;
    }
    if (validator.exitStatus() == QProcess::NormalExit && validator.exitCode() == 0)
        return true;
    error = QString::fromUtf8(validator.readAllStandardError()).trimmed();
    if (error.isEmpty())
        error = "Проверка настроек завершилась с ошибкой.";
    return false;
}

class SettingsDialog : public QDialog
{
public:
    SettingsDialog(const QString &path, const QString &fallback, const QByteArray &bytes, json_object *config,
                   bool creating = false, const QString &replaceDigest = {})
        : path(path), fallback(fallback), original(bytes), creating(creating), replaceDigest(replaceDigest),
          baseline(nullptr, json_object_put)
    {
        const QString project = stringValue(member(config, "name"), fallback);
        setWindowTitle((creating ? QString("Новый проект Swatch — %1") : QString("Настройки Swatch — %1")).arg(project));
        resize(700, 590);
        auto *layout = new QVBoxLayout(this);
        auto *tabs = new QTabWidget;
        layout->addWidget(tabs, 1);

        auto *build = page(tabs, "Сборка SCSS", "code-context", true);
        name = new QLineEdit(stringValue(member(config, "name")));
        name->setPlaceholderText(fallback);
        build->addRow("Имя проекта", name);
        projectRoot = directoryField(build, "Основная папка проекта",
            stringValue(member(config, "projectRoot"), QDir::toNativeSeparators(QFileInfo(path).absolutePath())), true);
        projectRoot->setToolTip("Папка, от которой отсчитываются относительные пути SCSS, CSS и Live Reload.");
        description = new QLineEdit(stringValue(member(config, "description")));
        build->addRow("Описание проекта", description);
        watch = directoryField(build, "Папка SCSS", stringValue(member(config, "watch")));

        targets = new QTableWidget(0, 2);
        targets->setHorizontalHeaderLabels({"Исходный SCSS", "Готовый CSS"});
        targets->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        targets->verticalHeader()->hide();
        targets->setSelectionMode(QAbstractItemView::SingleSelection);
        targets->setSelectionBehavior(QAbstractItemView::SelectRows);
        targets->setMinimumHeight(140);
        targets->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        if (auto *entries = member(config, "targets"); json_object_is_type(entries, json_type_object)) {
            json_object_object_foreach(entries, input, output) {
                addTarget(QString::fromUtf8(input), stringValue(output));
            }
        }
        build->addRow("Файлы сборки", targets);
        auto *rowButtons = new QHBoxLayout;
        auto *add = new QPushButton(settingsIcon("list-add"), "Добавить пару");
        auto *remove = new QPushButton(settingsIcon("paint-none"), "Удалить пару");
        remove->setEnabled(false);
        rowButtons->addWidget(add);
        rowButtons->addWidget(remove);
        auto *chooseInput = new QPushButton(settingsIcon("document-open"), "Обзор SCSS…");
        auto *chooseOutput = new QPushButton(settingsIcon("document-open"), "Обзор CSS…");
        chooseOutput->setEnabled(false);
        rowButtons->addWidget(chooseInput);
        rowButtons->addWidget(chooseOutput);
        build->addRow(rowButtons);
        connect(add, &QPushButton::clicked, this, [this] {
            addTarget({}, {});
            const int row = targets->rowCount() - 1;
            targets->setCurrentCell(row, 0);
            targets->editItem(targets->item(row, 0));
        });
        connect(remove, &QPushButton::clicked, this, [this] {
            if (targets->currentRow() >= 0)
                targets->removeRow(targets->currentRow());
        });
        connect(targets, &QTableWidget::itemSelectionChanged, this, [this, remove, chooseOutput] {
            const bool selection = !targets->selectedItems().isEmpty();
            remove->setEnabled(selection);
            chooseOutput->setEnabled(selection);
        });
        connect(chooseInput, &QPushButton::clicked, this, [this] { chooseTarget(false); });
        connect(chooseOutput, &QPushButton::clicked, this, [this] { chooseTarget(true); });
        auto *format = page(tabs, "Формат CSS", "format-indent-more");
        if (creating && targets->rowCount())
            targets->setCurrentCell(0, 0);
        style = new QComboBox;
        style->addItems({"Читаемый CSS", "Компактный CSS"});
        style->setCurrentIndex(stringValue(member(config, "style")) == "compressed");
        format->addRow("Вывод", style);
        indent = new QComboBox;
        indent->addItem("Как у компилятора", "native");
        indent->addItem("Пробелы", "spaces");
        indent->addItem("Табы", "tabs");
        indent->setCurrentIndex(qMax(0, indent->findData(stringValue(member(config, "cssIndent")))));
        format->addRow("Отступ", indent);
        indentWidth = new QSpinBox;
        indentWidth->setRange(1, 8);
        auto *width = member(config, "cssIndentWidth");
        indentWidth->setValue(width ? json_object_get_int(width) : 2);
        format->addRow("Пробелов на уровень", indentWidth);
        indentTabs = new QSpinBox;
        indentTabs->setRange(1, 8);
        auto *tabsPerLevel = member(config, "cssIndentTabs");
        indentTabs->setValue(tabsPerLevel ? json_object_get_int(tabsPerLevel) : 1);
        format->addRow("Табов на уровень", indentTabs);
        const auto updateIndent = [this, format] {
            const bool expanded = style->currentIndex() == 0;
            const QString mode = indent->currentData().toString();
            indent->setEnabled(expanded);
            format->setRowVisible(indentWidth, expanded && mode == "spaces");
            format->setRowVisible(indentTabs, expanded && mode == "tabs");
        };
        connect(style, &QComboBox::currentIndexChanged, this, updateIndent);
        connect(indent, &QComboBox::currentIndexChanged, this, updateIndent);
        updateIndent();
        sourceMap = checkbox(format, "Создавать карты исходников (.css.map)", json_object_get_boolean(member(config, "sourceMap")));

        auto *reload = page(tabs, "Live Reload", "globe");
        auto *options = member(config, "liveReload");
        const bool liveEnabled = json_object_is_type(options, json_type_object);
        live = checkbox(reload, "Обновлять страницу после изменений", liveEnabled);
        auto *liveFields = new QWidget;
        auto *liveForm = new QFormLayout(liveFields);
        liveForm->setContentsMargins(0, 0, 0, 0);
        liveForm->setFormAlignment(Qt::AlignTop);
        liveForm->setRowWrapPolicy(QFormLayout::DontWrapRows);
        liveForm->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
        liveForm->setVerticalSpacing(10);
        reload->addRow(liveFields);
        liveFields->setEnabled(liveEnabled);
        connect(live, &QCheckBox::toggled, liveFields, &QWidget::setEnabled);
        proxy = new QLineEdit(stringValue(member(options, "proxy"), "http://{name}"));
        liveForm->addRow("Исходный адрес сайта", proxy);
        auto *sourceAddress = browserLink();
        sourceAddress->setAccessibleName("Исходный адрес сайта");
        liveForm->addRow(QString(), sourceAddress);
        const auto updateSourceAddress = [this, sourceAddress] {
            const QString project = name->text().isEmpty() ? this->fallback : name->text();
            const QUrl url = sourceSiteUrl(proxy->text(), project);
            setBrowserLink(sourceAddress, url, "link-ext");
            sourceAddress->setToolTip(url.toDisplayString());
        };
        connect(proxy, &QLineEdit::textChanged, sourceAddress, updateSourceAddress);
        connect(name, &QLineEdit::textChanged, sourceAddress, updateSourceAddress);
        updateSourceAddress();
        port = new QSpinBox;
        port->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        port->setRange(1, 65535);
        auto *portValue = member(options, "port");
        const auto number = json_object_get_int64(portValue);
        port->setValue(number >= 1 && number <= 65535 ? int(number) : 8088);
        liveForm->addRow("Локальный порт", port);
        auto *localAddress = browserLink();
        localAddress->setToolTip("Новый порт начнёт работать после перезапуска Swatch.");
        liveForm->addRow("Адрес для браузера", localAddress);
        const auto updateAddress = [localAddress](int value) {
            setBrowserLink(localAddress, QUrl(QStringLiteral("http://localhost:%1").arg(value)), "link");
        };
        connect(port, &QSpinBox::valueChanged, localAddress, updateAddress);
        updateAddress(port->value());
        liveWatch = directoryField(liveForm, "Папка наблюдения", stringValue(member(options, "watch"), "."));
        extensions = listField(liveForm, "Расширения файлов",
            liveEnabled ? listText(member(options, "extensions")) : ".php\n.html\n.htm\n.tpl\n.scss\n.css\n.js\n.mjs");
        ignore = listField(liveForm, "Исключённые пути", listText(member(options, "ignore")));

        auto *advanced = page(tabs, "Дополнительно", "configure");
        notifications = checkbox(advanced, "Показывать системные уведомления",
                                 json_object_get_boolean(member(config, "notifications")));
        auto *trayValue = member(config, "tray");
        tray = checkbox(advanced, "Показывать значок в системном трее", !trayValue || json_object_get_boolean(trayValue));
        warnings = listField(advanced, "Скрывать предупреждения Sass", listText(member(config, "silenceDeprecations")));
        auto *postprocess = page(tabs, "Постобработка", "view-filter");
        auto *lightningValue = member(config, "lightningCss");
        auto *autoprefixerValue = member(config, "autoprefixer");
        processor = new QComboBox;
        processor->addItem("Без постобработки", "none");
        processor->addItem("Lightning CSS", "lightning");
        processor->addItem("Autoprefixer", "autoprefixer");
        processor->setCurrentIndex(qMax(0, processor->findData(cssProcessor(config))));
        postprocess->addRow("Обработчик", processor);

        browsers = listField(postprocess, "Browserslist", listText(member(lightningValue, "browsers")));
        browsers->setPlaceholderText("По умолчанию — последние две версии браузеров");
        autoBrowsers = listField(postprocess, "Browserslist", listText(member(autoprefixerValue, "browsers")));
        autoBrowsers->setPlaceholderText("По умолчанию — запрос Browserslist defaults");
        flexbox = new QComboBox;
        flexbox->addItems({"Добавлять все нужные префиксы", "Кроме синтаксиса 2009 года", "Отключить"});
        auto *flexValue = member(autoprefixerValue, "flexbox");
        flexbox->setCurrentIndex(stringValue(flexValue) == "no-2009" ? 1 :
            json_object_is_type(flexValue, json_type_boolean) && !json_object_get_boolean(flexValue) ? 2 : 0);
        postprocess->addRow("Flexbox", flexbox);
        grid = new QComboBox;
        grid->addItems({"Отключить", "Включить без авторазмещения", "Включить с авторазмещением"});
        auto *gridOption = member(autoprefixerValue, "grid");
        const QString gridValue = stringValue(gridOption);
        const bool noAutoplace = gridValue == "no-autoplace" ||
            (json_object_is_type(gridOption, json_type_boolean) && json_object_get_boolean(gridOption));
        grid->setCurrentIndex(gridValue == "autoplace" ? 2 : noAutoplace ? 1 : 0);
        postprocess->addRow("Grid для IE", grid);
        auto *removeValue = member(autoprefixerValue, "remove");
        removePrefixes = checkbox(postprocess, "Удалять устаревшие префиксы",
                                  !removeValue || json_object_get_boolean(removeValue));
        const auto showProcessorOptions = [this, postprocess] {
            const QString selected = processor->currentData().toString();
            const bool showAutoprefixer = selected == "autoprefixer";
            postprocess->setRowVisible(browsers, selected == "lightning");
            postprocess->setRowVisible(autoBrowsers, showAutoprefixer);
            postprocess->setRowVisible(flexbox, showAutoprefixer);
            postprocess->setRowVisible(grid, showAutoprefixer);
            postprocess->setRowVisible(removePrefixes, showAutoprefixer);
        };
        connect(processor, &QComboBox::currentIndexChanged, this, showProcessorOptions);
        showProcessorOptions();

        auto *hint = new QLabel(creating ? "После создания проект появится в списке Swatch."
                                        : "Swatch прочитает сохранённые параметры при следующем запуске.");
        hint->setWordWrap(true);
        layout->addWidget(hint);
        auto *buttons = new QHBoxLayout;
        buttons->addStretch();
        if (!creating) {
            auto *newProject = new QPushButton(settingsIcon("folder-new"), "Новый проект…");
            buttons->addWidget(newProject);
            connect(newProject, &QPushButton::clicked, this, [this] {
                if (!QProcess::startDetached(applicationFile("swatch"), {"--new-project"},
                                             QFileInfo(this->path).absolutePath()))
                    showError("Не удалось открыть мастер создания проекта.");
            });
        }
        auto *saveButton = new QPushButton(settingsIcon(creating ? "folder-new" : "save"),
                                            creating ? "Создать проект" : "Сохранить");
        buttons->addWidget(saveButton);
        connect(saveButton, &QPushButton::clicked, this, [this] { save(); });
        if (!creating) {
            auto *saveAndRestart = new QPushButton(settingsIcon("view-refresh"), "Сохранить и перезапустить");
            buttons->addWidget(saveAndRestart);
            connect(saveAndRestart, &QPushButton::clicked, this, [this] { save(true); });
        }
        auto *cancel = new QPushButton(settingsIcon("window-close"), "Отмена");
        buttons->addWidget(cancel);
        connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
        layout->addLayout(buttons);
        saveButton->setDefault(true);
        baseline = values();
    }

private:
    QFormLayout *page(QTabWidget *tabs, const QString &title, const QString &icon, bool fillHeight = false)
    {
        auto *scroll = new SettingsPage(fillHeight);
        tabs->addTab(scroll, settingsIcon(icon), title);
        return scroll->form;
    }

    QDir projectDirectory() const
    {
        const auto base = QFileInfo(path).dir();
        return QDir(base.absoluteFilePath(QDir::fromNativeSeparators(projectRoot->text())));
    }

    QLineEdit *directoryField(QFormLayout *form, const QString &label, const QString &value, bool root = false)
    {
        auto *field = new QLineEdit(value);
        auto *button = new QPushButton(settingsIcon("folder-open"), "Обзор…");
        auto *row = new QHBoxLayout;
        row->addWidget(field, 1);
        row->addWidget(button);
        form->addRow(label, row);
        connect(button, &QPushButton::clicked, this, [this, field, root] {
            const QDir project = root ? QFileInfo(path).dir() : projectDirectory();
            QString start = project.absoluteFilePath(QDir::fromNativeSeparators(field->text()));
            if (!QFileInfo(start).isDir())
                start = project.absolutePath();
            const QString chosen = QFileDialog::getExistingDirectory(this, "Выбрать папку", start);
            if (!chosen.isEmpty()) {
                const QString relative = project.relativeFilePath(chosen);
                field->setText(root || relative == ".." || relative.startsWith("../") ? chosen : relative);
            }
        });
        return field;
    }

    QCheckBox *checkbox(QFormLayout *form, const QString &label, bool checked)
    {
        auto *field = new QCheckBox(label);
        field->setChecked(checked);
        form->addRow(field);
        return field;
    }

    QPlainTextEdit *listField(QFormLayout *form, const QString &label, const QString &text)
    {
        auto *field = new QPlainTextEdit(text);
        field->setMaximumHeight(105);
        field->setPlaceholderText("По одному значению на строку");
        form->addRow(label, field);
        return field;
    }

    void addTarget(const QString &input, const QString &output)
    {
        const int row = targets->rowCount();
        targets->insertRow(row);
        targets->setItem(row, 0, new QTableWidgetItem(input));
        targets->setItem(row, 1, new QTableWidgetItem(output));
    }

    void chooseTarget(bool output)
    {
        int row = targets->currentRow();
        const QDir project = projectDirectory();
        QString start = project.absolutePath();
        if (row >= 0)
            start = project.absoluteFilePath(targets->item(row, output ? 1 : 0)->text());
        const QString chosen = output
            ? QFileDialog::getSaveFileName(this, "Выбрать файл CSS", start, "CSS (*.css)", nullptr, QFileDialog::DontConfirmOverwrite)
            : QFileDialog::getOpenFileName(this, "Выбрать исходный SCSS", start, "SCSS (*.scss)");
        if (chosen.isEmpty())
            return;
        const QString relative = project.relativeFilePath(chosen);
        if (row < 0) {
            addTarget(relative, {});
            row = targets->rowCount() - 1;
        } else {
            targets->item(row, output ? 1 : 0)->setText(relative);
        }
        if (!output && targets->item(row, 1)->text().isEmpty()) {
            const QFileInfo input(relative);
            const QString suggested = input.dir().filePath(input.completeBaseName() + ".css");
            targets->item(row, 1)->setText(QDir::cleanPath(suggested));
        }
        targets->setCurrentCell(row, output ? 1 : 0);
    }

    Json values() const
    {
        Json config(json_object_new_object(), json_object_put);
        auto *obj = config.get();
        json_object_object_add(obj, "name", jsonString(name->text()));
        json_object_object_add(obj, "projectRoot", jsonString(projectRoot->text().isEmpty() ? "." : projectRoot->text()));
        json_object_object_add(obj, "description", jsonString(description->text()));
        json_object_object_add(obj, "watch", jsonString(watch->text()));
        json_object_object_add(obj, "style", jsonString(style->currentIndex() ? "compressed" : "expanded"));
        json_object_object_add(obj, "cssIndent", jsonString(indent->currentData().toString()));
        json_object_object_add(obj, "cssIndentWidth", json_object_new_int(indentWidth->value()));
        json_object_object_add(obj, "cssIndentTabs", json_object_new_int(indentTabs->value()));
        json_object_object_add(obj, "cssProcessor", jsonString(processor->currentData().toString()));
        json_object_object_add(obj, "sourceMap", json_object_new_boolean(sourceMap->isChecked()));
        json_object_object_add(obj, "notifications", json_object_new_boolean(notifications->isChecked()));
        json_object_object_add(obj, "tray", json_object_new_boolean(tray->isChecked()));
        json_object_object_add(obj, "silenceDeprecations", jsonList(warnings));

        auto *files = json_object_new_object();
        for (int row = 0; row < targets->rowCount(); ++row) {
            const QByteArray input = targets->item(row, 0)->text().toUtf8();
            json_object_object_add(files, input.constData(), jsonString(targets->item(row, 1)->text()));
        }
        json_object_object_add(obj, "targets", files);

        auto *reload = live->isChecked() ? json_object_new_object() : json_object_new_boolean(false);
        if (live->isChecked()) {
            json_object_object_add(reload, "proxy", jsonString(proxy->text()));
            json_object_object_add(reload, "port", json_object_new_int(port->value()));
            json_object_object_add(reload, "watch", jsonString(liveWatch->text()));
            json_object_object_add(reload, "extensions", jsonList(extensions));
            json_object_object_add(reload, "ignore", jsonList(ignore));
        }
        json_object_object_add(obj, "liveReload", reload);

        auto *lightningOptions = json_object_new_object();
        Json queries(jsonList(browsers), json_object_put);
        if (json_object_array_length(queries.get()))
            json_object_object_add(lightningOptions, "browsers", queries.release());
        json_object_object_add(obj, "lightningCss", lightningOptions);

        auto *autoOptions = json_object_new_object();
        json_object_object_add(autoOptions, "browsers", jsonList(autoBrowsers));
        json_object_object_add(autoOptions, "flexbox", flexbox->currentIndex() == 1
            ? jsonString("no-2009") : json_object_new_boolean(flexbox->currentIndex() == 0));
        json_object_object_add(autoOptions, "grid", grid->currentIndex() == 0 ? json_object_new_boolean(false)
            : jsonString(grid->currentIndex() == 1 ? "no-autoplace" : "autoplace"));
        json_object_object_add(autoOptions, "remove", json_object_new_boolean(removePrefixes->isChecked()));
        json_object_object_add(obj, "autoprefixer", autoOptions);
        return config;
    }

    void showError(const QString &message)
    {
        QMessageBox warning(QMessageBox::Warning, "Настройки Swatch", message, QMessageBox::Ok, this);
        warning.setTextFormat(Qt::PlainText);
        warning.exec();
    }

    bool check(const QByteArray &bytes)
    {
        const QDir directory = QFileInfo(path).dir();
        QDir candidateDirectory = directory;
#ifdef Q_OS_WIN
        if (!creating)
            candidateDirectory = QDir::temp();
#endif
        QTemporaryFile candidate(candidateDirectory.filePath(".swatch-settings-XXXXXX"));
        if (!candidate.open() || candidate.write(bytes) != bytes.size() || !candidate.flush()) {
            showError("Не удалось создать временный файл для проверки в "
                      + QDir::toNativeSeparators(candidateDirectory.absolutePath()) + "\n" + candidate.errorString());
            return false;
        }

        candidate.close();
        QStringList args;
        if (creating) {
            args << "--init" << "--config" << candidate.fileName();
            if (!replaceDigest.isEmpty())
                args << "--replace-config" << replaceDigest;
            args << "--" << fallback << directory.absolutePath();
        } else {
            args << "--check-config" << "--config" << candidate.fileName();
#ifdef Q_OS_WIN
            args << "--project-dir" << directory.absolutePath();
#endif
        }
        QString error;
        if (runSettingsCommand(args, fallback, error))
            return true;
        showError(error);
        return false;
    }

    void save(bool restart = false)
    {
        const int result = restart ? SWATCH_SETTINGS_APPLY : QDialog::Accepted;
        const Json edited = values();
        if (size_t(targets->rowCount()) != size_t(json_object_object_length(member(edited.get(), "targets")))) {
            showError("Каждый исходный SCSS-файл должен быть указан только один раз.");
            return;
        }
        const bool changed = !json_object_equal(edited.get(), baseline.get());
        if (!creating && !changed && !restart) {
            accept();
            return;
        }

        const Json config = parseConfig(original);
        json_object_object_foreach(edited.get(), key, value) {
            auto *before = member(baseline.get(), key);
            if (json_object_equal(value, before))
                continue;
            auto *previous = member(config.get(), key);
            if ((qstrcmp(key, "liveReload") == 0 || qstrcmp(key, "lightningCss") == 0 || qstrcmp(key, "autoprefixer") == 0)
                && json_object_is_type(value, json_type_object)
                && json_object_is_type(previous, json_type_object)) {
                json_object_object_foreach(value, option, setting) {
                    if (!json_object_equal(setting, member(before, option)))
                        json_object_object_add(previous, option, json_object_get(setting));
                }
                if (qstrcmp(key, "lightningCss") == 0 && !member(value, "browsers"))
                    json_object_object_del(previous, "browsers");
            } else if (qstrcmp(key, "name") == 0 && name->text().isEmpty()) {
                json_object_object_del(config.get(), key);
            } else {
                json_object_object_add(config.get(), key, json_object_get(value));
            }
        }
        QByteArray bytes(json_object_to_json_string_ext(config.get(), JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE));
        bytes.append('\n');
        if (!check(bytes))
            return;
        if (creating) {
            accept();
            return;
        }

        const QString lockPath = settingsLockPath(path);
        QLockFile lock(lockPath);
        if (lockPath.isEmpty() || !lock.tryLock()) {
            showError("Не удалось заблокировать файл настроек для записи. Проверь права доступа или повтори попытку.");
            return;
        }
        QString readError;
        const QByteArray currentBytes = readSettingsFile(path, readError);
        if (!readError.isEmpty()) {
            showError("Не удалось прочитать " + QDir::toNativeSeparators(path) + "\n" + readError);
            return;
        }
        if (currentBytes != original || QFileInfo(path).isSymLink()) {
            showError("Файл настроек изменился. Открой настройки заново.");
            return;
        }
        if (changed) {
            // Close the atomic writer before trying the existing file.
            QString error;
            {
                QSaveFile file(path);
                if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
                    error = file.errorString();
            }
#ifdef Q_OS_WIN
            if (!error.isEmpty()) {
                QString fallbackError;
                if (writeExistingSettings(path, original, bytes, fallbackError))
                    error.clear();
                else
                    error += "\n" + fallbackError;
            }
#endif
            if (!error.isEmpty()) {
                showError("Не удалось сохранить " + QDir::toNativeSeparators(path) + "\n" + error);
                return;
            }
        }
        done(result);
    }

    const QString path;
    const QString fallback;
    const QByteArray original;
    const bool creating;
    const QString replaceDigest;
    Json baseline;
    QLineEdit *name, *projectRoot, *description, *watch, *proxy, *liveWatch;
    QTableWidget *targets;
    QComboBox *style, *indent, *processor, *flexbox, *grid;
    QCheckBox *sourceMap, *live, *notifications, *tray, *removePrefixes;
    QSpinBox *port, *indentWidth, *indentTabs;
    QPlainTextEdit *extensions, *ignore, *warnings, *browsers, *autoBrowsers;
};

void restartRunning(const QString &path, const QString &fallback)
{
    QProcess restart;
    hideConsoleWindow(restart);
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("SWATCH_SERVICE_PROJECT", fallback);
    restart.setProcessEnvironment(environment);
    restart.start(applicationFile("swatch"), {"--restart-running", "--config", path});
    if (restart.waitForFinished(30000) && restart.exitStatus() == QProcess::NormalExit && restart.exitCode() == 0)
        return;

    const QString detail = QString::fromUtf8(restart.readAllStandardError()).trimmed();
    if (restart.state() != QProcess::NotRunning) {
        restart.kill();
        restart.waitForFinished();
    }
    QMessageBox warning(QMessageBox::Warning, "Настройки Swatch",
                        detail.isEmpty() ? "Настройки сохранены. Не удалось подтвердить перезапуск Swatch."
                                         : "Настройки сохранены. " + detail);
    warning.setTextFormat(Qt::PlainText);
    warning.exec();
}

void newProject()
{
    QDialog wizard;
    wizard.setWindowTitle("Новый проект Swatch");
    wizard.resize(520, 0);
    auto *form = new QFormLayout(&wizard);
    auto *alias = new QLineEdit;
    form->addRow("Имя проекта", alias);
    const QDir current = QDir::current();
    auto *folder = new QLineEdit(current.absolutePath());
    auto *browse = new QPushButton(settingsIcon("folder-open"), "Обзор…");
    auto *location = new QHBoxLayout;
    location->addWidget(folder, 1);
    location->addWidget(browse);
    form->addRow("Каталог проекта", location);
    QObject::connect(browse, &QPushButton::clicked, &wizard, [folder, &wizard] {
        const QString chosen = QFileDialog::getExistingDirectory(&wizard, "Каталог проекта", folder->text());
        if (!chosen.isEmpty())
            folder->setText(chosen);
    });
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText("Далее");
    buttons->button(QDialogButtonBox::Ok)->setIcon(settingsIcon("go-next"));
    buttons->button(QDialogButtonBox::Cancel)->setText("Отмена");
    buttons->button(QDialogButtonBox::Cancel)->setIcon(settingsIcon("dialog-cancel"));
    form->addRow(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &wizard, &QDialog::reject);
    QString path, name, replaceDigest;
    bool imported = false;
    QObject::connect(buttons, &QDialogButtonBox::accepted, &wizard, [&] {
        name = alias->text().trimmed();
        const QFileInfo selected(folder->text());
        if (name.isEmpty() || folder->text().trimmed().isEmpty() || !selected.isDir()) {
            QMessageBox::warning(&wizard, wizard.windowTitle(), "Укажи имя проекта и существующий каталог.");
            return;
        }
        path = QDir(selected.canonicalFilePath()).filePath("swatch.json");
        replaceDigest.clear();
        if (QFileInfo(path).exists() || QFileInfo(path).isSymLink()) {
#ifdef Q_OS_WIN
            QMessageBox question(QMessageBox::Question, wizard.windowTitle(),
                                 "В этом каталоге уже есть swatch.json.", QMessageBox::Cancel, &wizard);
            question.setInformativeText("Можно использовать прежние настройки или создать новые. При замене Swatch сохранит копию старого файла.");
            auto *use = question.addButton("Использовать существующий", QMessageBox::AcceptRole);
            auto *create = question.addButton("Создать новый", QMessageBox::ActionRole);
            question.button(QMessageBox::Cancel)->setText("Отмена");
            question.setDefaultButton(use);
            question.exec();
            if (question.clickedButton() == use) {
                QString error;
                if (!runSettingsCommand({"--init", "--use-existing", "--", name, QFileInfo(path).absolutePath()}, name, error)) {
                    QMessageBox::warning(&wizard, wizard.windowTitle(), error);
                    return;
                }
                imported = true;
            } else if (question.clickedButton() == create) {
                QFile current(path);
                if (!current.open(QIODevice::ReadOnly)) {
                    QMessageBox::warning(&wizard, wizard.windowTitle(), current.errorString());
                    return;
                }
                replaceDigest = QString::fromLatin1(QCryptographicHash::hash(current.readAll(), QCryptographicHash::Sha256).toHex());
            } else {
                return;
            }
#else
            QMessageBox::warning(&wizard, wizard.windowTitle(), "В этом каталоге уже есть swatch.json.");
            return;
#endif
        }
        wizard.accept();
    });
    if (wizard.exec() != QDialog::Accepted)
        return;
    if (imported) {
        QMessageBox::information(nullptr, wizard.windowTitle(), "Проект добавлен с существующими настройками.");
        return;
    }

    QFile file(QCoreApplication::applicationDirPath() + "/swatch.default.json");
    const auto config = file.open(QIODevice::ReadOnly) ? parseConfig(file.readAll()) : Json(nullptr, json_object_put);
    if (!json_object_is_type(config.get(), json_type_object)) {
        QMessageBox::warning(nullptr, wizard.windowTitle(), "Не удалось прочитать шаблон настроек Swatch.");
        return;
    }
    auto *obj = config.get();
    json_object_object_add(obj, "name", jsonString(name));
    const QDir root = QFileInfo(path).dir();
    if (!QFileInfo(root.filePath("www/assets/scss/main.scss")).isFile()) {
        const bool scss = QFileInfo(root.filePath("scss")).isDir();
        json_object_object_add(obj, "watch", jsonString(scss ? "scss" : "."));
        auto *targets = json_object_new_object();
        json_object_object_add(targets, scss ? "scss/main.scss" : "main.scss", jsonString("css/main.css"));
        json_object_object_add(obj, "targets", targets);
    }
    const QByteArray defaults(json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN));
    SettingsDialog dialog(path, name, defaults, obj, true, replaceDigest);
    if (dialog.exec() == QDialog::Accepted)
        QMessageBox::information(nullptr, wizard.windowTitle(), "Проект создан и добавлен в список Swatch.");
}

} // namespace

int main(int argc, char **argv)
{
#ifdef Q_OS_WIN
    QApplication app(argc, argv);
    const QStringList arguments = app.arguments();
#else
    QStringList arguments;
    for (int i = 0; i < argc; i++)
        arguments << QFile::decodeName(argv[i]);
    int qtArgc = 1;
    char *qtArgs[] = {argv[0], nullptr};
    QApplication app(qtArgc, qtArgs);
#endif
    const bool creating = arguments.size() == 2 && arguments[1] == "--new-project";
    const bool fromTray = arguments.size() == 4 && arguments[3] == "--from-tray";
    if (!creating && arguments.size() != 3 && !fromTray)
        return 1;
    const QString path = creating ? QString() : QFileInfo(arguments[1]).canonicalFilePath();
    const QString fallback = creating ? QString() : arguments[2];
    app.setApplicationName("Swatch");
    app.setWindowIcon(QIcon(QCoreApplication::applicationDirPath() + "/icons/icon.svg"));
    if (creating) {
        newProject();
        return 0;
    }
    QString readError;
    const QByteArray bytes = readSettingsFile(path, readError);
    const Json config = parseConfig(bytes);
    if (!readError.isEmpty() || !json_object_is_type(config.get(), json_type_object)) {
        const QString detail = readError.isEmpty() ? "Проверь формат swatch.json." : readError;
        QMessageBox warning(QMessageBox::Warning, "Настройки Swatch",
                            "Не удалось прочитать " + QDir::toNativeSeparators(path) + "\n" + detail);
        warning.setTextFormat(Qt::PlainText);
        warning.exec();
        return 0;
    }
    SettingsDialog dialog(path, fallback, bytes, config.get());
    if (dialog.exec() == SWATCH_SETTINGS_APPLY) {
        if (fromTray)
            return SWATCH_SETTINGS_APPLY;
        restartRunning(path, fallback);
    }
    return 0;
}
