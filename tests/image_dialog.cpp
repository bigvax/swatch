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
    const QByteArray raw = R"({"tray":false,"liveReload":false,"images":{"input":"art","output":"out","thumbnail":80}})";
    QFile file(path);
    requireTest(file.open(QIODevice::WriteOnly) && file.write(raw) == raw.size(), "write");
    file.close();
    requireTest(root.mkdir("art") && QFile::copy("doc/help-2.png", root.filePath("art/Photo.PNG")), "input");
    for (int pass = 0; pass < 2; ++pass) {
        requireTest(file.open(QIODevice::ReadOnly), "read");
        auto data = file.readAll();
        file.close();
        auto config = parseConfig(data);
        SettingsDialog dialog(path, "Demo", data, config.get());
        auto tabs = dialog.findChild<QTabWidget *>();
        tabs->setCurrentIndex(tabs->count() - 1);
        dialog.show();
        app.processEvents();
        int flags = 0;
        for (auto field : tabs->currentWidget()->findChildren<QCheckBox *>()) {
            if (!field->text().startsWith("Удалять ")) continue;
            requireTest(field->isChecked() == (pass == 1), "cleanup flag");
            if (!pass) field->click();
            ++flags;
        }
        requireTest(flags == 3, "three flags");
        if (pass) break;
        QPushButton *preview = nullptr, *save = nullptr;
        for (auto button : dialog.findChildren<QPushButton *>()) {
            if (button->text() == "Показать план…") preview = button;
            if (button->text() == "Сохранить") save = button;
        }
        requireTest(preview && save, "buttons");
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
        save->click();
        requireTest(dialog.result() == QDialog::Accepted, "save");
    }
    qInfo("Image dialog OK: cancel, preview, save, reopen");
}
