#define main settings_entry
#include "../src/settings.cpp"
#undef main
#include <QTemporaryDir>
#include <QTimer>

static void check(bool ok, const char *step)
{
    if (!ok) qFatal("Project test: %s", step);
}

static void putFile(const QString &path, const QByteArray &data)
{
    QFile f(path);
    check(f.open(QIODevice::WriteOnly) && f.write(data) == data.size(), "write fixture");
}

int main(int argc, char **argv)
{
    QTemporaryDir tmp;
    check(tmp.isValid(), "temp");
    qputenv("XDG_CONFIG_HOME", tmp.path().toUtf8());
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    app.setApplicationName("Swatch");
    app.setQuitOnLastWindowClosed(false);
    // The shared Windows/Linux tray title must not depend on hover.
    {
        swatch::TrayMenu menu;
        menu.addAction("Настройки");
        auto *header = qobject_cast<QWidgetAction *>(menu.actions().first());
        auto *label = header ? qobject_cast<QLabel *>(header->defaultWidget()) : nullptr;
        check(label && !header->isEnabled(), "tray title non-interactive");
        menu.setProject("LoL", "Сайт");
        const int shortHeight = menu.sizeHint().height();
        const int shortLabelHeight = label->minimumHeight();
        check(label->text() == "<b>LoL</b> — Сайт", "tray title short");
        const QString description = "Длинное описание & <сайта> с несколькими словами, которое не помещается в одну строку";
        menu.setProject("LoL", description);
        app.processEvents();
        check(label->text() == "<b>LoL</b> — " + description.toHtmlEscaped(), "tray title full escaped description");
        check(label->wordWrap() && label->maximumWidth() == 380 &&
              label->minimumHeight() > shortLabelHeight, "tray title wraps");
        check(menu.sizeHint().height() > shortHeight, "tray menu expands vertically");
        menu.setProject("LoL", "Сайт");
        app.processEvents();
        check(label->minimumHeight() == shortLabelHeight && menu.sizeHint().height() == shortHeight,
              "tray title shrinks for short description");
        menu.setProject("LoL", QString());
        check(label->text() == "<b>LoL</b>", "tray title empty description");
    }
    QTimer::singleShot(20000, [] { qFatal("Wizard timeout"); });
    QDir root(QFileInfo(tmp.path()).canonicalFilePath());
    for (const auto &dir : {"swatch", "lol/src", "Первый/src", "Второй/src"})
        check(root.mkpath(dir), "folders");
    const auto source = root.filePath("lol/swatch.json");
    const auto output = root.filePath("lol/swatch-template.json");
#ifdef Q_OS_WIN
    // The real --init helper uses the Windows profile. Only use a clean CI account.
    check(qEnvironmentVariable("GITHUB_ACTIONS") == "true", "requires disposable Windows runner");
    QDir profile(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation));
    const auto registry = profile.filePath("projects.json");
    check(profile.mkpath(".") && !QFileInfo::exists(registry), "clean registry");
#else
    const auto registry = root.filePath("swatch/projects.json");
#endif
    const auto data = QByteArray(R"({"name":"lol","watch":"src","targets":{"src/site.scss":"css/site.css"},"description":"Original","notifications":true,"liveReload":{"proxy":"http://lol","port":8088,"watch":".","extensions":[".css"],"lan":true,"cssMode":"styles"},"logMaxRows":900,"extra":123,"tasks":{"hello":{"command":["echo","ok"]}}})").replace("src/site.scss", root.filePath("lol/src/site.scss").toUtf8());
    putFile(source, data);
    putFile(registry, "{\"lol\":\"" + root.filePath("lol").toUtf8() + "\"}");
    // The picker reads current names/descriptions, not the registry alias.
    // Duplicate names stay distinct; incomplete or invalid metadata falls back.
    const auto displayConfig = root.filePath("Первый/swatch.json");
    putFile(displayConfig, R"({"name":"Lands of Lore","description":"Русское описание <сайта>"})");
    const auto duplicateConfig = root.filePath("Второй/swatch.json");
    putFile(duplicateConfig, R"({"name":"Lands of Lore"})");
    const auto invalidConfig = root.filePath("broken.json");
    putFile(invalidConfig, "{broken");
    QTreeWidget picker;
    populateProjectPicker(&picker, projectSamples());
    check(picker.topLevelItemCount() == 1 && picker.topLevelItem(0)->text(1) == "Original", "picker registry");
    populateProjectPicker(&picker, {{"lol", source}, {"alias1", displayConfig},
                                   {"alias2", duplicateConfig}, {"fallback", invalidConfig},
                                   {"missing", root.filePath("missing.json")}});
    check(picker.topLevelItemCount() == 4 && picker.columnCount() == 2, "picker rows and columns");
    QMap<QString, QTreeWidgetItem *> byAlias;
    for (int i = 0; i < picker.topLevelItemCount(); ++i) {
        auto *item = picker.topLevelItem(i);
        byAlias.insert(item->data(0, ProjectAliasRole).toString(), item);
    }
    check(byAlias["lol"] && byAlias["lol"]->text(0) == "lol" && byAlias["lol"]->text(1) == "Original", "picker existing metadata");
    check(byAlias["alias1"] && byAlias["alias1"]->text(0) == "Lands of Lore" &&
          byAlias["alias1"]->text(1) == "Русское описание <сайта>" &&
          byAlias["alias1"]->data(0, ProjectConfigRole).toString() == displayConfig, "picker name description and config");
    check(byAlias["alias2"] && byAlias["alias2"]->text(0) == "Lands of Lore" &&
          byAlias["alias2"]->text(1).isEmpty() &&
          byAlias["alias2"]->data(0, ProjectConfigRole).toString() == duplicateConfig, "picker duplicate names");
    check(byAlias["fallback"] && byAlias["fallback"]->text(0) == "fallback" &&
          byAlias["fallback"]->text(1).isEmpty(), "picker invalid metadata fallback");
    check(picker.currentItem(), "picker initial selection");
    // Remove the fixture files so that the existing wizard tests can create
    // new projects in these same folders.
    check(QFile::remove(displayConfig) && QFile::remove(duplicateConfig), "picker fixture cleanup");
    if (app.arguments().contains("--picker-only")) {
        qInfo("Project picker OK");
        return 0;
    }
    auto sample = parseConfig(R"({
        "watch":"missing","targets":{"keep.scss":"css/out.css","missing.scss":"css/other.css"},
        "liveReload":{"watch":"missing","staticRoutes":{"/ok/":"lol/src","/skip/":"missing"},
                      "proxyRoutes":{"/api/":"http://api"}},
        "javascript":{"entry":"missing.js","output":"out.js"},
        "images":{"input":"missing","output":"output"}
    })");
    putFile(root.filePath("keep.scss"), "body {}");
    adaptSample(sample.get(), root);
    auto *live = member(sample.get(), "liveReload");
    auto *files = member(sample.get(), "targets");
    check(member(files, "keep.scss") && !member(files, "missing.scss"), "filter SCSS");
    check(stringValue(member(sample.get(), "watch")) == "." &&
          stringValue(member(live, "watch")) == ".", "watch fallbacks");
    check(member(member(live, "staticRoutes"), "/ok/") && !member(member(live, "staticRoutes"), "/skip/") &&
          member(member(live, "proxyRoutes"), "/api/"), "filter routes");
    check(!member(sample.get(), "javascript") && !member(sample.get(), "images") &&
          member(sample.get(), "disabledImages"), "disable missing inputs");
    adaptSample(sample.get(), QDir(root.filePath("lol/src")));
    check(!member(live, "staticRoutes") && !sampleNeedsSetup(sample.get()), "keep proxy routes");
    json_object_object_del(live, "proxyRoutes");
    check(sampleNeedsSetup(sample.get()), "empty sample");
    auto cfg = parseConfig(data);
    QString error;
    check(!writeTemplate(source, source, "bad", error), "protect project");
    error.clear();
    auto bad = parseConfig(R"({"targets":{"one.scss":"../outside.css"}})");
    check(!makePortable(bad.get(), root, error), "reject outside paths");
    error.clear();
    auto flags = parseConfig(R"({"images":{"removeRenamed":true,"removeStale":true,"removeMissing":true},"tasks":{"test":{}}})");
    prepareSample(flags.get(), "test", true);
    check(member(flags.get(), "tasks") && !json_object_get_boolean(member(member(flags.get(),"images"),"removeStale")), "opt in tasks");
    auto paused = parseConfig(R"({"disabledImages":{"input":"art","output":"img","removeStale":true}})");
    check(makePortable(paused.get(), root, error), "export paused images");
    prepareSample(paused.get(), "test", false);
    auto retained = member(paused.get(), "disabledImages");
    check(retained && !member(paused.get(), "images") && stringValue(member(retained, "input")) == "art" &&
          !json_object_get_boolean(member(retained, "removeStale")), "copy paused without cleanup");
    SettingsDialog editor(source, "lol", data, cfg.get());
    editor.show();
    app.processEvents();
    auto *tabs = editor.findChild<QTabWidget *>();
    check(tabs->count() == 5 && tabs->tabText(1) == "Live Reload", "tab order");
    QCheckBox *filesNotice = nullptr, *scssNotice = nullptr;
    for (auto *box : editor.findChildren<QCheckBox *>()) {
        if (box->text() == "Уведомлять об изменениях файлов") filesNotice = box;
        if (box->text() == "Уведомлять о компиляции SCSS") scssNotice = box;
    }
    check(filesNotice && scssNotice && filesNotice->isChecked() && scssNotice->isChecked(), "legacy notifications");
    filesNotice->setChecked(false);
    check(scssNotice->isEnabled() && scssNotice->isChecked(), "independent SCSS notification");
    auto *page = tabs->widget(0);
    QGroupBox *format = nullptr, *scss = nullptr;
    for (auto *group : page->findChildren<QGroupBox *>()) {
        if (group->title() == "Настройки SCSS") scss = group;
        if (group->title() == "Формат CSS") format = group;
    }
    check(scss && format && scss->geometry().right() < format->geometry().left(), "two columns");
    auto *advancedPage = tabs->widget(2);
    QStringList sections;
    for (auto *group : advancedPage->findChildren<QGroupBox *>())
        sections << group->title();
    check(sections == QStringList{"Уведомления и трей", "Журнал ошибок PHP", "Журнал Swatch", "Предупреждения Sass"}, "advanced sections");
    // Browse a directory and both paths in the new-pair dialog, then cancel
    // a second addition. The Qt fileNameEdit works with non-native dialogs.
    check(root.mkpath("lol/src/archive") && root.mkpath("lol/css"), "SCSS folders");
    putFile(root.filePath("lol/src/other.scss"), "body {}");
    auto choosePath = [&](const QString &path) {
        auto *chooser = qobject_cast<QFileDialog *>(app.activeModalWidget());
        check(chooser, "SCSS file chooser");
        auto *fileName = chooser->findChild<QLineEdit *>("fileNameEdit");
        check(fileName, "SCSS chooser input");
        fileName->setText(QDir::toNativeSeparators(path));
        static_cast<QDialog *>(chooser)->accept();
    };
    QPlainTextEdit *excluded = nullptr;
    for (auto *field : scss->findChildren<QPlainTextEdit *>())
        if (field->accessibleName() == "Исключённые папки SCSS") excluded = field;
    QPushButton *excludeBrowse = nullptr, *addPair = nullptr;
    for (auto *button : scss->findChildren<QPushButton *>()) {
        if (button->accessibleName() == "Обзор исключённых папок SCSS") excludeBrowse = button;
        if (button->text() == "Добавить пару…") addPair = button;
    }
    check(excluded && excludeBrowse && addPair, "SCSS browse controls");
    QTimer::singleShot(100, [&] { choosePath(root.filePath("lol/src/archive")); });
    excludeBrowse->click();
    check(excluded->toPlainText() == "src/archive", "browse exclusion");
    excluded->setPlainText("src/archive\nsrc/vendor");
    auto *pairs = scss->findChild<QTableWidget *>();
    check(pairs && pairs->rowCount() == 1, "initial pairs");
    QTimer::singleShot(100, [&] {
        auto *dialog = qobject_cast<QDialog *>(app.activeModalWidget());
        check(dialog && dialog->windowTitle() == "Добавить пару SCSS → CSS", "pair dialog");
        QLineEdit *input = nullptr, *output = nullptr;
        for (auto *field : dialog->findChildren<QLineEdit *>()) {
            if (field->accessibleName() == "Исходный SCSS") input = field;
            if (field->accessibleName() == "Готовый CSS") output = field;
        }
        QPushButton *inputBrowse = nullptr, *outputBrowse = nullptr;
        for (auto *button : dialog->findChildren<QPushButton *>()) {
            if (button->accessibleName() == "Обзор Исходный SCSS") inputBrowse = button;
            if (button->accessibleName() == "Обзор Готовый CSS") outputBrowse = button;
        }
        check(input && output && inputBrowse && outputBrowse, "pair browse controls");
        QTimer::singleShot(100, [&] { choosePath(root.filePath("lol/src/other.scss")); });
        inputBrowse->click();
        check(input->text() == "src/other.scss" && output->text() == "src/other.css", "SCSS and suggested CSS");
        QTimer::singleShot(100, [&] { choosePath(root.filePath("lol/css/other.css")); });
        outputBrowse->click();
        check(output->text() == "css/other.css", "CSS path");
        dialog->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Ok)->click();
    });
    addPair->click();
    check(pairs->rowCount() == 2 && pairs->item(1, 0)->text() == "src/other.scss" &&
          pairs->item(1, 1)->text() == "css/other.css", "new pair");
    QTimer::singleShot(100, [&] {
        auto *dialog = qobject_cast<QDialog *>(app.activeModalWidget());
        check(dialog, "cancel pair dialog");
        dialog->reject();
    });
    addPair->click();
    check(pairs->rowCount() == 2, "cancel leaves pairs");
    pairs->removeRow(1);
    auto controls = format->findChildren<QComboBox *>();
    auto sizes = format->findChildren<QSpinBox *>();
    check(controls.size() == 2 && sizes.size() == 2, "format controls");
    controls[1]->setCurrentIndex(controls[1]->findData("spaces"));
    check(sizes[0]->isVisible() && !sizes[1]->isVisible(), "spaces");
    controls[0]->setCurrentIndex(1);
    check(!controls[1]->isEnabled() && !sizes[0]->isVisible(), "compact");
    controls[0]->setCurrentIndex(0);
    controls[1]->setCurrentIndex(controls[1]->findData("tabs"));
    check(!sizes[0]->isVisible() && sizes[1]->isVisible(), "tabs");
    sizes[1]->setValue(3);
    format->findChild<QCheckBox *>()->setChecked(true);
    for (auto *box : editor.findChildren<QGroupBox *>()) {
        check(box->font().bold(), "bold section");
        for (auto *field : box->findChildren<QLineEdit *>())
            check(!field->font().bold(), "normal input");
    }
    for (auto *line : editor.findChildren<QLineEdit *>())
        if (line->text() == "Original") line->setText("Edited");
    QTimer::singleShot(100, [&] {
        auto *dialog = qobject_cast<QFileDialog *>(app.activeModalWidget());
        check(dialog, "export chooser");
        static_cast<QDialog *>(dialog)->accept();
    });
    for (auto *b : editor.findChildren<QPushButton *>())
        if (b->text() == "Экспорт настроек…") b->click();
    editor.close();
    auto copy = parseConfig(readSettingsFile(output, error));
    check(!json_object_get_boolean(member(copy.get(), "notifications")) &&
          json_object_get_boolean(member(copy.get(), "scssNotifications")), "SCSS notification export");
    check(error.isEmpty() && stringValue(member(copy.get(), "description")) == "Edited", "unsaved changes");
    check(stringValue(member(copy.get(), "cssIndent")) == "tabs" &&
          json_object_get_int(member(copy.get(), "cssIndentTabs")) == 3 &&
          json_object_get_boolean(member(copy.get(), "sourceMap")), "CSS format export");
    check(readSettingsFile(source, error) == data, "unchanged");
    check(listText(member(copy.get(), "scssExclude")) == "src/archive\nsrc/vendor", "SCSS exclusions export");
    for (int mode : {1, 2}) {
        const auto alias = QString(mode == 1 ? "Первый" : "Второй");
        const auto folder = root.filePath(alias);
        putFile(folder + "/src/site.scss", "body {color:red;}");
        QTimer::singleShot(100, [&] {
            auto *wizard = app.activeModalWidget();
            check(wizard, "open wizard");
            auto fields = wizard->findChildren<QLineEdit *>();
            fields.at(0)->setText(alias);
            fields.at(1)->setText(folder);
            wizard->findChild<QComboBox *>()->setCurrentIndex(mode);
            fields.at(2)->setText(output);
            QTimer::singleShot(150, [&] {
                auto *dialog = app.activeModalWidget();
                check(dialog, "settings");
                for (auto *b : dialog->findChildren<QPushButton *>())
                    if (b->text() == "Создать проект") {
                        QTimer::singleShot(250, [] {
                            auto *info = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
                            if (!info || !info->text().startsWith("Проект создан"))
                                qFatal("Create failed: %s", info ? qPrintable(info->text()) : "no confirmation");
                            info->accept();
                        });
                        b->click();
                        return;
                    }
                qFatal("No create button");
            });
            wizard->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Ok)->click();
        });
        newProject();
        const auto path = folder + "/swatch.json";
        check(QFileInfo(projectSamples().value(alias)) == QFileInfo(path), "registration");
        auto result = parseConfig(readSettingsFile(path, error));
        auto *obj = result.get();
        check(stringValue(member(obj, "name")) == alias && !member(obj,"projectRoot"), "identity");
        check(!member(obj, "tasks") && !json_object_get_boolean(member(member(obj, "liveReload"), "lan")), "defaults");
        check(member(member(obj,"targets"),"src/site.scss") && json_object_get_int(member(obj,"extra")) == 123, "paths and unknowns");
        check(stringValue(member(obj,"description")) == (mode == 1 ? "Original" : "Edited"), "source");
    }
    check(readSettingsFile(source, error) == data, "source unchanged");
    QTimer::singleShot(100, [&] {
        auto *dialog = qobject_cast<QDialog *>(app.activeModalWidget());
        check(dialog, "tray picker");
        auto *tree = dialog->findChild<QTreeWidget *>();
        check(tree && tree->topLevelItemCount() == 3, "tray picker projects");
        bool currentDisabled = false;
        for (int i = 0; i < tree->topLevelItemCount(); ++i) {
            auto *item = tree->topLevelItem(i);
            if (item->data(0, ProjectAliasRole).toString() == "lol")
                currentDisabled = item->isDisabled();
        }
        check(currentDisabled && tree->currentItem() && !tree->currentItem()->isDisabled(), "current project");
        dialog->reject();
    });
    check(pickTrayProject(source).isEmpty(), "cancel tray switch");
    // Existing-project import stages the entire template, retains the project
    // identity, and only writes on explicit save.
    putFile(root.filePath("lol/src/site.scss"), "body {color:red;}");
    json_object_object_add(copy.get(), "name", jsonString("different-project"));
    json_object_object_add(member(copy.get(), "liveReload"), "staticRoutes",
                           json_object_get(parseConfig(R"({"/docs/":"src"})").get()));
    json_object_object_add(copy.get(), "tasks", json_object_get(member(cfg.get(), "tasks")));
    const auto importFile = root.filePath("lol/import.json");
    putFile(importFile, QByteArray(json_object_to_json_string_ext(copy.get(), JSON_C_TO_STRING_PLAIN)));
    for (bool save : {false, true}) {
        SettingsDialog existing(source, "lol", data, cfg.get());
        existing.show();
        app.processEvents();
        bool importButton = false;
        for (auto *button : existing.findChildren<QPushButton *>())
            if (button->text() == "Импорт настроек…") importButton = true;
        check(importButton, "import button");
        QTimer::singleShot(100, [&] {
            auto *confirm = qobject_cast<QMessageBox *>(app.activeModalWidget());
            if (!confirm || !confirm->checkBox() || confirm->checkBox()->isChecked())
                qFatal("Import confirmation: %s", confirm ? qPrintable(confirm->text()) : "no message box");
            confirm->button(QMessageBox::Ok)->click();
        });
        existing.importFromFile(importFile);
        app.processEvents(); // queued rebuild
        check(readSettingsFile(source, error) == data, "import staged");
        bool description = false;
        for (auto *line : existing.findChildren<QLineEdit *>())
            if (line->text() == "Edited") description = true;
        check(description, "imported form");
        auto *liveTab = existing.findChild<QTabWidget *>()->widget(1);
        auto *routeTable = liveTab->findChild<QTableWidget *>();
        check(routeTable && routeTable->rowCount() == 1, "imported routes");
        auto *routeCell = routeTable->cellWidget(0, 2);
        check(routeCell && routeCell->findChild<QComboBox *>() &&
              routeCell->layout()->contentsMargins().left() >= 4, "route selector inset");
        if (save) {
            for (auto *button : existing.findChildren<QPushButton *>())
                if (button->text() == "Сохранить") { button->click(); break; }
            check(existing.result() == QDialog::Accepted, "save imported");
            auto result = parseConfig(readSettingsFile(source, error));
            check(stringValue(member(result.get(), "name")) == "lol" &&
                  stringValue(member(result.get(), "description")) == "Edited" &&
                  listText(member(result.get(), "scssExclude")) == "src/archive\nsrc/vendor" &&
                  json_object_get_int(member(result.get(), "extra")) == 123 &&
                  !member(result.get(), "tasks"), "import saved");
        } else {
            existing.reject();
            check(readSettingsFile(source, error) == data, "cancel import");
        }
    }
#ifdef Q_OS_WIN
    check(QFile::remove(registry), "remove test registry");
#endif
    qInfo("Project wizard, import and export OK");
}
