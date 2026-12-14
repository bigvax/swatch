// Exercise the actual settings dialog next to the packaged engine and Node runtime.
#define main settings_entry
#include "../src/settings.cpp"
#undef main
#include <QTimer>
#include <QTemporaryDir>

static void requireTest(bool ok, const char *step)
{
    if (!ok) qFatal("Image settings test failed: %s", step);
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    QTimer::singleShot(45000, [] { qFatal("Image settings timed out"); });
    QTemporaryDir temp;
    requireTest(temp.isValid(), "temp");
    const QDir root(temp.path());
    const QString path = root.filePath("swatch.json");
    const QByteArray raw = R"({"tray":false,"liveReload":false,"images":{"input":"art","output":"out","thumbnail":80,"quality":71,"watch":false,"exclude":["drafts"],"convertFolders":{"art/news":"webp"}}})";
    QFile file(path);
    requireTest(file.open(QIODevice::WriteOnly) && file.write(raw) == raw.size(), "write");
    file.close();
    requireTest(root.mkdir("art") && QFile::copy("doc/help-2.png", root.filePath("art/Photo.PNG")), "input");
    QByteArray saved;
    for (int pass = 0; pass < 4; ++pass) {
        requireTest(file.open(QIODevice::ReadOnly), "read");
        auto data = file.readAll();
        file.close();
        auto config = parseConfig(data);
        SettingsDialog dialog(path, "Demo", data, config.get());
        auto tabs = dialog.findChild<QTabWidget *>();
        tabs->setCurrentIndex(tabs->count() - 1);
        dialog.show();
        app.processEvents();
        QCheckBox *enabled = nullptr;
        int flags = 0;
        for (auto field : tabs->currentWidget()->findChildren<QCheckBox *>()) {
            if (field->text() == "Обрабатывать изображения") enabled = field;
            if (!field->text().startsWith("Удалять ")) continue;
            requireTest(field->isChecked() == (pass != 0), "cleanup flag");
            if (!pass) field->click();
            ++flags;
        }
        requireTest(flags == 3, "three flags");
        QPushButton *sizes = nullptr;
        for (auto button : tabs->currentWidget()->findChildren<QPushButton *>())
            if (button->accessibleName() == "Миниатюры") sizes = button;
        requireTest(sizes != nullptr, "thumbnail settings");
        QPushButton *preview = nullptr, *save = nullptr, *run = nullptr;
        for (auto button : dialog.findChildren<QPushButton *>()) {
            if (button->text() == "Показать план…") preview = button;
            if (button->text() == "Обработать сейчас") run = button;
            if (button->text() == "Сохранить") save = button;
        }
        requireTest(enabled && preview && save && run, "buttons");
        const bool active = pass != 2;
        requireTest(enabled->isChecked() == active && preview->isEnabled() == active &&
                    run->isEnabled() == active && sizes->isEnabled() == active, "saved state");
        if (pass) {
            auto options = member(config.get(), active ? "images" : "disabledImages");
            requireTest(options && !member(config.get(), active ? "disabledImages" : "images"), "one section");
            requireTest(sizes->text().contains("80, 160"), "reopen multiple sizes");
            requireTest(!member(options, "thumbnail"), "legacy size replaced");
            if (pass == 1) saved = json_object_to_json_string(options);
            else {
                auto expected = parseConfig(saved);
                requireTest(json_object_equal(expected.get(), options), "preserve all options");
            }
            if (pass == 3) break;
            enabled->click();
            requireTest(run->isEnabled() != active, "toggle after reopen");
            save->click();
            requireTest(dialog.result() == QDialog::Accepted, "save toggle");
            continue;
        }
        for (auto field : tabs->currentWidget()->findChildren<QCheckBox *>()) {
            if (field->text() != "Обрабатывать изображения") continue;
            field->click();
            requireTest(!run->isEnabled(), "disabled");
            field->click();
        }
        QTimer::singleShot(0, [] {
            auto modal = QApplication::activeModalWidget();
            requireTest(modal != nullptr, "cancel");
            modal->close();
        });
        preview->click();
        QTimer poll;
        QObject::connect(&poll, &QTimer::timeout, [&] {
            auto modal = QApplication::activeModalWidget();
            if (!modal) return;
            auto table = modal->findChild<QTableWidget *>();
            if (!table || !table->rowCount()) return;
            requireTest(table->rowCount() == 2 && table->item(0,0)->text() == "Создать", "plan");
            poll.stop();
            modal->close();
        });
        poll.start(100);
        preview->click();
        requireTest(!poll.isActive() && !root.exists("out") &&
                    root.entryList({"*.json"}, QDir::Files | QDir::Hidden).size() == 1, "no writes");
        requireTest(file.open(QIODevice::ReadOnly) && file.readAll() == raw, "unsaved");
        file.close();
        QTimer::singleShot(0, [] {
            auto modal = QApplication::activeModalWidget();
            requireTest(modal != nullptr, "thumbnail dialog");
            auto table = modal->findChild<QTableWidget *>();
            requireTest(table && table->rowCount() == 1 && table->item(0, 2)->text() == "Photo-thumb.jpg", "legacy suffix");
            for (auto b : modal->findChildren<QPushButton *>())
                if (b->text() == "Добавить размер") b->click();
            requireTest(table->rowCount() == 2, "second size");
            auto suffix = qobject_cast<QLineEdit *>(table->cellWidget(1, 1));
            suffix->setText("-preview");
            requireTest(table->item(1, 2)->text() == "Photo-preview.jpg", "name preview");
            modal->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Ok)->click();
        });
        sizes->click();
        QTimer::singleShot(0, [] {
            auto prompt = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            requireTest(prompt != nullptr, "confirm cleanup");
            prompt->button(QMessageBox::No)->click();
        });
        run->click();
        requireTest(!root.exists("out"), "cancel run");
        QTimer::singleShot(0, [] {
            auto prompt = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            requireTest(prompt != nullptr, "confirm run");
            prompt->button(QMessageBox::Yes)->click();
        });
        QTimer finished;
        QObject::connect(&finished, &QTimer::timeout, [&] {
            auto modal = QApplication::activeModalWidget();
            if (!modal) return;
            auto buttons = modal->findChild<QDialogButtonBox *>();
            if (!buttons || !buttons->isEnabled()) return;
            auto output = modal->findChild<QPlainTextEdit *>();
            requireTest(output != nullptr, "run report");
            qInfo().noquote() << output->toPlainText();
            finished.stop();
            modal->close();
        });
        finished.start(100);
        run->click();
        requireTest(!finished.isActive() && root.exists("out/Photo.PNG") &&
                    root.exists("out/Photo-thumb.PNG") && root.exists("out/Photo-preview.PNG"),
                    "manual run uses unsaved sizes");
        requireTest(file.open(QIODevice::ReadOnly) && file.readAll() == raw, "manual run does not save");
        file.close();
        save->click();
        requireTest(dialog.result() == QDialog::Accepted, "save");
    }
    qInfo("Image dialog OK: cancel, preview, manual processing, save, disable, reopen, re-enable");
}
