// Test the shared writer together with the real log viewer.
#define main log_viewer_entry
#include "../src/log_viewer.cpp"
#undef main
#include <QTemporaryDir>

static void check(bool ok, const char *step)
{
    if (!ok)
        qFatal("Log rotation failed: %s", step);
}

static QByteArray contents(const QString &path)
{
    QFile file(path);
    check(file.open(QIODevice::ReadOnly), "read");
    return file.readAll();
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QTemporaryDir temp;
    check(temp.isValid(), "temporary directory");
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, temp.path());
    const auto log = temp.filePath("Проект.log");
    const auto php = temp.filePath("php.log");
    const auto first = log + ".archives/1.log";
    const auto second = log + ".archives/2.log";
    auto config = swatch::parseConfig(R"({"logMaxRows":100,"logMaxMiB":1,"logArchives":2})");
    auto limits = swatch::LogLimits::from(config.get());
    auto append = [&](const QByteArray &data) {
        check(swatch::appendLog(log, data, limits), "append");
    };
    QByteArray line(1024 * 1024 - 1, 'a');
    line += '\n';
    append(line);
    check(!QFileInfo::exists(first), "exact threshold");
    append("two\n" + line + "four\n");
    check(contents(first) == line && contents(second) == "two\n" && contents(log) == "four\n", "archive order");
    limits.archives = 1;
    append("five\n");
    check(!QFileInfo::exists(second) && contents(first) == line, "lower retention");
    limits.archives = 0;
    append(line + "six\n");
    check(!QFileInfo::exists(first) && contents(log) == "six\n", "no archives");
    limits.archives = 2;
    append(line + "seven\n");
    check(swatch::appendLog(php, "external\n", {}), "external fixture");
    LogViewer viewer("Test", {}, log, php, true, limits.rows);
    viewer.show();
    auto poll = [] {
        QEventLoop loop;
        QTimer::singleShot(600, &loop, &QEventLoop::quit);
        loop.exec();
    };
    poll();
    QByteArray batch;
    for (int i = 0; i < 150; ++i)
        batch += "row-" + QByteArray::number(i) + "\n";
    append(batch);
    poll();
    auto *model = viewer.findChild<QListView *>()->model();
    check(model->rowCount() == 100 && model->index(0, 0).data().toString().endsWith("row-50"), "visible rows");
    append(line + "rotated\n");
    poll();
    check(model->index(99, 0).data().toString().endsWith("rotated"), "follow rotation");
    for (auto *button : viewer.findChildren<QPushButton *>()) {
        if (button->text() != "Очистить журнал")
            continue;
        QTimer::singleShot(0, [] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            check(box, "clear confirmation");
            box->button(QMessageBox::Yes)->click();
        });
        button->click();
        break;
    }
    check(contents(log).isEmpty() && model->rowCount() == 0 && !QFileInfo::exists(first)
          && !QFileInfo::exists(second) && contents(php) == "external\n", "clear only owned files");
    append("again\n");
    poll();
    check(model->rowCount() == 1, "follow after clear");
    qInfo("Log rotation and viewer OK");
}
