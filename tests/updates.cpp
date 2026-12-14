#include "../src/updates.h"
#include <QFile>
#include <QTemporaryDir>
#include "../src/update_schedule.h"
#include <QDebug>

using namespace swatch;

static void check(bool value, const char *step)
{
    if (!value) qFatal("Updates: %s", step);
}

int main(int argc, char **argv)
{
    QTemporaryDir dir;
    check(dir.isValid(), "schedule directory");
    const auto flag = dir.filePath("updates.enabled");
    check(!scheduleUpdate(flag, true, true, 100000), "opt-in only");
    check(scheduleUpdate(flag, true, false, 100000), "opt in");
    check(!scheduleUpdate(flag, true, true, 186399), "not yet");
    check(scheduleUpdate(flag, true, true, 186400), "daily");
    check(!scheduleUpdate(flag, true, true, 186400), "other project");
    check(scheduleUpdate(flag, false) && !scheduleUpdate(flag, true, true, 300000), "opt out");
    const QByteArray fixture = R"({"tag_name":"v0.3.100","draft":false,"prerelease":false,"assets":[
        {"name":"swatch-0.3.100-win-x64.zip","state":"uploaded","browser_download_url":"https://github.com/bigvax/swatch/releases/download/v0.3.100/swatch-0.3.100-win-x64.zip"},
        {"name":"swatch-0.3.100-win-x64-setup.exe","state":"uploaded","browser_download_url":"https://example.org/setup.exe"},
        {"name":"swatch-site_0.3.100-1_amd64.deb","state":"uploaded","browser_download_url":"https://github.com/bigvax/swatch/releases/download/v0.3.100/swatch-site_0.3.100-1_amd64.deb"}]})";
    for (bool win : {true, false}) {
        const auto release = parseRelease(fixture, "0.3.99", win);
        check(release.newer && release.downloads.size() == 1, "asset filtering");
        check(release.downloads.first().second.endsWith(win ? ".zip" : ".deb"), "platform");
        check(!parseRelease(fixture, "0.3.100", win).newer, "equal");
        check(!parseRelease(fixture, "0.4.0", win).newer, "older");
        check(!parseRelease("{}", "0.3.32", win).error.isEmpty(), "invalid");
        check(!parseRelease(QByteArray(fixture).replace("false","true"), "0.3.32", win).newer, "draft");
        check(!parseRelease(QByteArray(fixture).replace("100","100-rc1"), "0.3.32", win).newer, "suffix");
        if (argc == 2) {
            QFile file(QString::fromLocal8Bit(argv[1]));
            check(file.open(QIODevice::ReadOnly), "live fixture");
            auto live = parseRelease(file.readAll(), "0.0.1", win);
            check(live.newer && live.downloads.size() == 2, "live release assets");
            qInfo() << live.version << live.downloads;
        }
    }
    check(!releaseError(CURLE_OK, 429).isEmpty() && !releaseError(CURLE_OPERATION_TIMEDOUT, 0).isEmpty(), "errors");
    qInfo("Updates OK");
}
