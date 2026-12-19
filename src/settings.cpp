#ifdef __linux__
#include "breeze_desktop.h"
#include <QStyleHints>
#endif

#include <QApplication>
#include <QBuffer>
#include <QButtonGroup>
#include <QRadioButton>
#include <QCheckBox>
#include <QComboBox>
#include <QMenu>
#include "tray_menu.h"
#include <QCursor>
#include <QSet>
#include <QCryptographicHash>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QLibraryInfo>
#include <QHeaderView>
#include <QIcon>
#include <QImage>
#include <QImageReader>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QLockFile>
#include <QListWidget>
#include <QShortcut>
#include <QMessageBox>
#include <QPainter>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScreen>
#include <QSvgRenderer>
#include <QScrollBar>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QRegularExpression>
#include <QJsonArray>
#include <QJsonDocument>
#include <QGridLayout>
#include <QStandardPaths>
#include <QMap>
#include <QTemporaryFile>
#include <QTextBrowser>
#include <QTextCursor>
#include <QUrl>
#include <QVBoxLayout>
#include <QVersionNumber>

#include <json-c/json.h>
#include <memory>
#ifdef Q_OS_WIN
#include <fcntl.h>
#include <io.h>
#endif

#include "breeze_icons.h"
#include "lan.h"
#include "settings_protocol.h"
#include "settings_json.h"
#include "project_log.h"
#include "updates.h"
#include "update_schedule.h"
#include <QTimer>
#include "project_template.h"
#include "project_picker.h"
#include "vendor/qrcodegen/qrcodegen.h"

namespace {

using namespace swatch;

#ifdef Q_OS_LINUX
class XfceTheme : public QObject
{
public:
    XfceTheme()
    {
        if (!breeze_is_xfce())
            return;
        bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
        if (!bus)
            return;
        subscription = breeze_watch_xfce_theme(bus, themeChanged, this);
        connect(QApplication::styleHints(), &QStyleHints::colorSchemeChanged, this,
                [this] { updatePalette(); }, Qt::QueuedConnection);
        updatePalette();
    }

    ~XfceTheme() override
    {
        if (subscription)
            g_dbus_connection_signal_unsubscribe(bus, subscription);
        g_clear_object(&bus);
    }

private:
    static void themeChanged(GDBusConnection *, const char *, const char *, const char *, const char *,
                             GVariant *parameters, gpointer data)
    {
        if (breeze_xfce_theme_changed(parameters))
            static_cast<XfceTheme *>(data)->updatePalette();
    }

    void updatePalette()
    {
        const int dark = breeze_xfce_theme_dark(bus);
        if (usingFallback) {
            QApplication::setPalette(QPalette());
            usingFallback = false;
        }
        const bool nativeDark = QApplication::palette().color(QPalette::Window).lightness() < 128;
        if (dark < 0 || nativeDark == bool(dark))
            return;

        // Some Qt platform themes do not follow Xfconf. Keep icons and widgets on the same palette.
        const auto colors = breeze_default_palette(dark);
        const QColor surface(colors.colors[BREEZE_BACKGROUND]);
        const QColor text(colors.colors[BREEZE_TEXT]);
        const QColor accent(dark ? colors.colors[BREEZE_ACCENT] : "#005fa3");
        QPalette palette(surface, surface);
        palette.setColor(QPalette::Base, dark ? surface.darker(120) : QColor(Qt::white));
        palette.setColor(QPalette::AlternateBase, surface);
        palette.setColor(QPalette::ToolTipBase, surface);
        palette.setColor(QPalette::ToolTipText, text);
        palette.setColor(QPalette::Highlight, accent);
        palette.setColor(QPalette::HighlightedText, dark ? surface : QColor(Qt::white));
        palette.setColor(QPalette::Accent, accent);
        palette.setColor(QPalette::Link, accent);
        QApplication::setPalette(palette);
        usingFallback = true;
    }

    GDBusConnection *bus = nullptr;
    guint subscription = 0;
    bool usingFallback = false;
};
#endif

const char *iconExtension()
{
    static const bool svgSupported = QImageReader::supportedImageFormats().contains("svg");
    return svgSupported ? ".svg" : ".png";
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

class BrowserLink : public QLabel
{
public:
    explicit BrowserLink(const QString &iconName) : icon(breezeIcon(iconName))
    {
        setTextFormat(Qt::RichText);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setMinimumWidth(1);
        setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        setTextInteractionFlags(Qt::TextBrowserInteraction);
        setOpenExternalLinks(true);
    }

    void setUrl(const QUrl &address)
    {
        url = address;
        updateText();
    }

protected:
    void changeEvent(QEvent *event) override
    {
        QLabel::changeEvent(event);
        if (event->type() == QEvent::PaletteChange || event->type() == QEvent::EnabledChange)
            updateText();
    }

private:
    void updateText()
    {
        if (url.isEmpty()) {
            setText("—");
            return;
        }
        QBuffer png;
        png.open(QIODevice::WriteOnly);
        icon.pixmap(14, 14, isEnabled() ? QIcon::Normal : QIcon::Disabled).save(&png, "PNG");
        setText(QStringLiteral("<a href=\"%1\">%2&nbsp;<img src=\"data:image/png;base64,%3\" width=\"14\" height=\"14\"></a>")
                    .arg(url.toString(QUrl::FullyEncoded).toHtmlEscaped(), url.toDisplayString().toHtmlEscaped(),
                         QString::fromLatin1(png.data().toBase64())));
    }

    QIcon icon;
    QUrl url;
};

QPixmap lanQrCode(const QUrl &url)
{
    constexpr int version = 4, border = 4, scale = 4;
    uint8_t work[qrcodegen_BUFFER_LEN_FOR_VERSION(version)], code[sizeof work];
    if (url.isEmpty() || !qrcodegen_encodeText(url.toEncoded().constData(), work, code, qrcodegen_Ecc_MEDIUM,
                                             qrcodegen_VERSION_MIN, version, qrcodegen_Mask_AUTO, true))
        return {};

    const int size = qrcodegen_getSize(code);
    QImage image((size + 2 * border) * scale, (size + 2 * border) * scale, QImage::Format_RGB32);
    image.fill(Qt::white);
    QPainter painter(&image);
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x)
            if (qrcodegen_getModule(code, x, y))
                painter.fillRect((x + border) * scale, (y + border) * scale, scale, scale, Qt::black);
    painter.end();
    return QPixmap::fromImage(image);
}

void showLanPreview(QWidget *parent, int port)
{
    QDialog dialog(parent);
    dialog.setWindowTitle("Предпросмотр в локальной сети");
    dialog.setMinimumWidth(420);
    auto *details = new QFormLayout(&dialog);
    auto *hosts = new QComboBox;
    details->addRow("Локальный IP", hosts);
    auto *address = new BrowserLink("link");
    address->setAccessibleName("Адрес для телефона");
    details->addRow("Адрес для телефона", address);
    auto *qr = new QLabel;
    qr->setAccessibleName("QR-код для телефона");
    details->addRow(QString(), qr);
    auto *hint = new QLabel;
    hint->setWordWrap(true);
    details->addRow(hint);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    buttons->button(QDialogButtonBox::Close)->setText("Закрыть");
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    details->addRow(buttons);

    const auto updateAddress = [=] {
        QUrl url;
        if (!hosts->currentText().isEmpty()) {
            url.setScheme("http");
            url.setHost(hosts->currentText());
            url.setPort(port);
        }
        address->setUrl(url);
        address->setToolTip(url.toDisplayString());
        qr->setPixmap(lanQrCode(url));
        details->setRowVisible(address, !url.isEmpty());
        details->setRowVisible(qr, !url.isEmpty());
        hint->setText(url.isEmpty() ? "Локальный IPv4-адрес не найден. Подключись к локальной сети."
            : "Открой ссылку на телефоне в той же сети. Настройка применяется после перезапуска Swatch.");
    };
    QStringList addresses;
    lan_foreach_address([](const char *text, uint32_t, uint32_t, void *data) {
        static_cast<QStringList *>(data)->append(QString::fromLatin1(text));
    }, &addresses);
    addresses.removeDuplicates();
    hosts->addItems(addresses);
    details->setRowVisible(hosts, addresses.size() > 1);
    QObject::connect(hosts, &QComboBox::currentTextChanged, &dialog, updateAddress);
    updateAddress();
    dialog.exec();
}

void showSettingsHelp(QWidget *parent, const QString &topic)
{
    const QDir runtime(QCoreApplication::applicationDirPath());
    QFile file;
    for (const QString &root : QStringList{"doc/", "../doc/", "../../share/doc/swatch-site/"}) {
        file.setFileName(runtime.filePath(root + "help.md"));
        if (file.open(QIODevice::ReadOnly))
            break;
    }
    const QStringList pages = file.isOpen()
        ? QString::fromUtf8(file.readAll()).split("\n## ").mid(1) : QStringList{};
    if (pages.isEmpty()) {
        QMessageBox::warning(parent, "Справка Swatch", "Не удалось прочитать doc/help.md. Проверь установку Swatch.");
        return;
    }

    QDialog dialog(parent);
    dialog.setWindowTitle("Справка Swatch");
    dialog.resize(980, 720);
    auto *layout = new QVBoxLayout(&dialog);
    auto *search = new QLineEdit;
    search->setPlaceholderText("Поиск по всем разделам (Ctrl+F)");
    search->setClearButtonEnabled(true);
    layout->addWidget(search);
    auto *row = new QHBoxLayout;
    layout->addLayout(row, 1);
    auto *contents = new QListWidget;
    contents->setAccessibleName("Содержание");
    row->addWidget(contents);
    auto *view = new QTextBrowser;
    view->setOpenLinks(false);
    view->document()->setDocumentMargin(16);
    view->document()->setBaseUrl(QUrl::fromLocalFile(QFileInfo(file).absoluteFilePath()));
    row->addWidget(view, 1);
    int initial = 0;
    for (const auto &page : pages) {
        const auto title = page.section('\n', 0, 0).trimmed();
        if (title == topic)
            initial = contents->count();
        contents->addItem(title);
    }
    contents->setFixedWidth(contents->sizeHintForColumn(0) + 32);
    QObject::connect(contents, &QListWidget::currentRowChanged, &dialog, [&](int index) {
        if (index < 0) {
            view->setPlainText("Совпадений нет. Попробуй другое слово.");
            return;
        }
        view->setMarkdown("## " + pages.at(index));
        view->moveCursor(QTextCursor::Start);
        if (!search->text().trimmed().isEmpty())
            view->find(search->text().trimmed());
    });
    QObject::connect(search, &QLineEdit::textChanged, &dialog, [&](const QString &value) {
        const QString query = value.trimmed();
        const int previous = contents->currentRow();
        int first = -1;
        contents->setCurrentRow(-1);
        for (int i = 0; i < pages.size(); ++i) {
            const bool match = pages.at(i).contains(query, Qt::CaseInsensitive);
            contents->item(i)->setHidden(!match);
            if (match && (first < 0 || i == previous))
                first = i;
        }
        contents->setCurrentRow(first);
    });
    auto *find = new QShortcut(QKeySequence::Find, &dialog);
    QObject::connect(find, &QShortcut::activated, search, [search] {
        search->setFocus();
        search->selectAll();
    });
    contents->setCurrentRow(initial);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    buttons->button(QDialogButtonBox::Close)->setText("Закрыть");
    buttons->button(QDialogButtonBox::Close)->setAutoDefault(false);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.exec();
}

QLabel *aboutText(const QString &html)
{
    auto *text = new QLabel;
    text->setTextFormat(Qt::RichText);
    text->setTextInteractionFlags(Qt::TextBrowserInteraction);
    text->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    text->setWordWrap(true);
    text->setOpenExternalLinks(true);
    text->setText(html);
    return text;
}

void setLicenseText(QTextBrowser *browser, QString text)
{
    text.replace("\r\n", "\n").replace('\r', '\n');
    browser->setPlainText(text);
    static const QRegularExpression links(QStringLiteral(
        R"link(https?://[^\s<>"'()\[\]{}]+|(?:mailto:)?[\w.%+-]+@[\w.-]+\.[a-zA-Z]{2,})link"));
    auto matches = links.globalMatch(text);
    QTextCursor cursor(browser->document());
    while (matches.hasNext()) {
        const auto match = matches.next();
        QString target = match.captured();
        while (!target.isEmpty() && QStringLiteral(".,;:!?").contains(target.back()))
            target.chop(1);
        cursor.setPosition(match.capturedStart());
        cursor.setPosition(match.capturedStart() + target.size(), QTextCursor::KeepAnchor);
        QTextCharFormat link;
        link.setAnchor(true);
        link.setAnchorHref(target.startsWith("http") || target.startsWith("mailto:")
                               ? target : "mailto:" + target);
        link.setForeground(browser->palette().link());
        link.setFontUnderline(true);
        cursor.mergeCharFormat(link);
    }
}

class AboutArtwork final : public QWidget
{
public:
    explicit AboutArtwork(const QString &path) : renderer(path)
    {
        setAccessibleName("Эмблема Swatch");
        setFixedSize(renderer.defaultSize().scaled(170, 170, Qt::KeepAspectRatio));
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        renderer.render(&painter, QRectF(rect()));
    }

private:
    QSvgRenderer renderer;
};

class UpdateDialog : public QDialog
{
public:
    explicit UpdateDialog(QWidget *parent = nullptr) : QDialog(parent)
    {
        setWindowTitle("Обновления Swatch");
        setMinimumWidth(470);
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(18, 16, 18, 14);
        layout->setSpacing(12);
        auto *top = new QHBoxLayout;
        auto *logo = new QLabel;
        logo->setPixmap(windowIcon().pixmap(40, 40));
        top->addWidget(logo);
        auto *texts = new QVBoxLayout;
        status = new QLabel;
        status->setTextFormat(Qt::PlainText);
        auto font = status->font();
        font.setBold(true);
        status->setFont(font);
        texts->addWidget(status);
        texts->addWidget(new QLabel("Установлена версия " SWATCH_VERSION));
        top->addLayout(texts, 1);
        layout->addLayout(top);
        links = new QLabel;
        links->setOpenExternalLinks(true);
        links->setTextFormat(Qt::RichText);
        layout->addWidget(links);
        auto *daily = new QCheckBox("Проверять при запуске проекта не чаще раза в сутки");
        daily->setToolTip("Общая настройка для всех проектов с включённым значком в трее.");
        daily->setChecked(QFileInfo(updatePreference()).isFile());
        connect(daily, &QCheckBox::clicked, this, [this, daily](bool checked) {
            if (!scheduleUpdate(updatePreference(), checked)) {
                daily->setChecked(!checked);
                QMessageBox::warning(this, windowTitle(), "Не удалось сохранить настройку проверки обновлений.");
            }
        });
        layout->addWidget(daily);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
        retry = buttons->addButton("Проверить ещё раз", QDialogButtonBox::ActionRole);
        retry->setIcon(breezeIcon("view-refresh"));
        buttons->button(QDialogButtonBox::Close)->setText("Закрыть");
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        layout->addWidget(buttons);
        connect(retry, &QPushButton::clicked, this, [this] { checkNow(); });
        hideConsoleWindow(request);
        connect(&request, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart)
                showFailure("Не удалось запустить проверку обновлений.");
        });
        connect(&request, &QProcess::finished, this, [this](int code, QProcess::ExitStatus exit) {
            const auto error = QString::fromUtf8(request.readAllStandardError()).trimmed();
            const auto data = request.readAllStandardOutput();
            if (exit != QProcess::NormalExit || code != 0) {
                showFailure(error.isEmpty() ? "Не удалось проверить обновления." : error);
                return;
            }
#ifdef Q_OS_WIN
            constexpr bool windows = true;
#else
            constexpr bool windows = false;
#endif
            display(parseRelease(data, SWATCH_VERSION, windows));
        });
    }

    ~UpdateDialog() override
    {
        request.disconnect(this);
        if (request.state() != QProcess::NotRunning) {
            request.kill();
            request.waitForFinished(1000);
        }
    }

    void checkNow(bool silent = false)
    {
        background = silent;
        retry->setEnabled(false);
        status->setText("Проверяю обновления на GitHub…");
        links->setText(releasesLink());
        request.start(QCoreApplication::applicationFilePath(), {"--fetch-release"});
    }

    void display(const Release &release)
    {
        if (background) {
            if (!release.newer || !QFileInfo(updatePreference()).isFile()) {
                QCoreApplication::quit();
                return;
            }
            background = false;
            show();
        }
        if (!release.error.isEmpty()) {
            showFailure(release.error);
            return;
        }
        retry->setEnabled(true);
        status->setText(release.newer ? "Доступна версия " + release.version : "Новых версий нет");
        QStringList items;
        for (const auto &asset : release.downloads)
            items << QString("<a href='%1'>%2</a>").arg(asset.second, asset.first);
        items << QString("<a href='%1'>Описание выпуска %2</a>").arg(release.page, release.version);
        links->setText(items.join(" &nbsp;·&nbsp; "));
        adjustSize();
    }

private:
    static QString releasesLink()
    {
        return "<a href='https://github.com/bigvax/swatch/releases'>Все выпуски на GitHub</a>";
    }

    void showFailure(const QString &message)
    {
        if (background) {
            QCoreApplication::quit();
            return;
        }
        status->setText(message);
        links->setText(releasesLink());
        retry->setEnabled(true);
    }

    bool background = false;
    QLabel *status, *links;
    QPushButton *retry;
    QProcess request;
};


void showAbout()
{
    QDialog dialog;
    dialog.setWindowTitle("О\u00a0программе Swatch");
    dialog.resize(750, 490);
    auto *layout = new QVBoxLayout(&dialog);
    auto *header = new QHBoxLayout;
    const QDir runtime(QCoreApplication::applicationDirPath());
    const QIcon icon(runtime.filePath("icons/icon" + QString::fromLatin1(iconExtension())));
    dialog.setWindowIcon(icon);
    auto *appIcon = new QLabel;
    appIcon->setPixmap(icon.pixmap(32, 32));
    header->addWidget(appIcon);
#ifdef Q_OS_WIN
    const QString platform = "Windows";
#else
    const QString platform = "Linux";
#endif
    auto *title = new QLabel(QStringLiteral("<h2>Swatch для&nbsp;%1&nbsp;v%2</h2>")
                             .arg(platform, QStringLiteral(SWATCH_VERSION).toHtmlEscaped()));
    header->addWidget(title, 1);
    auto *updates = new QPushButton(breezeIcon("view-refresh"), "Проверить обновления…");
    header->addWidget(updates);
    QObject::connect(updates, &QPushButton::clicked, &dialog, [&dialog] {
        UpdateDialog check(&dialog);
        check.checkNow();
        check.exec();
    });
    layout->addLayout(header);
    auto *tabs = new QTabWidget;
    layout->addWidget(tabs, 1);

    auto *overview = new QWidget;
    auto *overviewLayout = new QHBoxLayout(overview);
    overviewLayout->setContentsMargins(16, 16, 16, 16);
    overviewLayout->setSpacing(18);
    auto *picture = new AboutArtwork(runtime.filePath("icons/about.svg"));
    overviewLayout->addWidget(picture, 0, Qt::AlignVCenter);
    overviewLayout->addWidget(aboutText(
        "<p style='line-height:110%'><b>Swatch</b> следит за&nbsp;файлами локального сайта "
        "и&nbsp;автоматически собирает CSS при&nbsp;изменении SCSS. При&nbsp;необходимости Swatch "
        "обрабатывает CSS с&nbsp;помощью Lightning&nbsp;CSS или&nbsp;Autoprefixer.</p>"
        "<p style='line-height:110%'>Live&nbsp;Reload применяет новые стили без&nbsp;перезагрузки страницы. "
        "При&nbsp;изменении PHP, шаблонов, HTML или&nbsp;JavaScript Swatch перезагружает страницу "
        "в&nbsp;браузере. Если одновременно изменился SCSS, Swatch сперва дожидается сборки.</p>"
        "<p style='line-height:110%'>Из&nbsp;трея можно открыть сайт, настройки и&nbsp;журнал проекта. "
        "В&nbsp;журнале видны результаты сборки и&nbsp;ошибки Sass, а&nbsp;при&nbsp;подключении журнала PHP "
        "появляются и&nbsp;сообщения сервера.</p>"
        "<p>Домашняя&nbsp;страница: <a href='https://github.com/bigvax/swatch'>github.com/bigvax/swatch</a></p>"
        "<p>Автор: Максим&nbsp;Живлюк,&nbsp;2026</p>"
        "<p>Код Swatch распространяется по&nbsp;<a href='https://github.com/bigvax/swatch/blob/main/LICENSE'>лицензии&nbsp;MIT</a></p>"
        "<p>Авторское право &copy;&nbsp;2026, Максим&nbsp;Живлюк</p>"), 1);
    tabs->addTab(overview, "О\u00a0программе");

    const struct { QString name; QString description; } components[] = {
        {"Dart\u00a0Sass", "компиляция SCSS в\u00a0CSS."},
        {"Lightning\u00a0CSS", "постобработка CSS."},
        {"Autoprefixer, PostCSS, Browserslist и\u00a0Node.js", "добавление браузерных префиксов."},
        {"Qt\u00a0" + QLibraryInfo::version().toString(), "окна настроек, справки и\u00a0журнала."},
        {"GLib, libevent, libcurl и\u00a0json-c", "обработка событий, HTTP и\u00a0конфигурации."},
        {"QR Code Generator", "QR-коды для предпросмотра в локальной сети."},
        {"SVGO", "оптимизация векторных изображений SVG."},
        {"Sharp и libvips", "обработка изображений и создание миниатюр."},
        {"KDE\u00a0Breeze", "часть значков интерфейса."}
    };
    QString softwareHtml = QStringLiteral("<table width='100%' cellspacing='8' cellpadding='0'>");
    for (const auto &component : components) {
        softwareHtml += QStringLiteral(
            "<tr><td width='36%' valign='top'><p style='margin:0; line-height:130%'><b>%1</b></p></td>"
            "<td valign='top'><p style='margin:0; line-height:130%'>%2</p></td></tr>")
            .arg(component.name.toHtmlEscaped(), component.description.toHtmlEscaped());
    }
    softwareHtml += QStringLiteral("</table>");
    auto *software = aboutText(softwareHtml);
    auto softwareFont = software->font();
    if (softwareFont.pointSizeF() > 0)
        softwareFont.setPointSizeF(softwareFont.pointSizeF() * 1.1);
    else
        softwareFont.setPixelSize(qRound(softwareFont.pixelSize() * 1.1));
    software->setFont(softwareFont);
    software->setContentsMargins(20, 12, 20, 12);
    tabs->addTab(software, "Используемое\u00a0ПО");

    auto *licenses = new QWidget;
    auto *licenseLayout = new QVBoxLayout(licenses);
    auto *licenseChoice = new QComboBox;
    licenseChoice->setAccessibleName("Лицензия");
    auto *licenseText = new QTextBrowser;
    licenseText->setOpenExternalLinks(true);
    licenseText->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    licenseLayout->addWidget(licenseChoice);
    licenseLayout->addWidget(licenseText, 1);
    const QStringList docRoots = {"doc/", "../doc/", "../../share/doc/swatch-site/", "../licenses/", "", "../"};
    const struct { const char *label; const char *name; } notices[] = {
        {"Swatch\u00a0(MIT)", "LICENSE"},
        {"Dart\u00a0Sass", "dart-sass-LICENSE.txt"}, {"Lightning\u00a0CSS", "lightningcss-NOTICES.txt"},
        {"json-c", "json-c-LICENSE.txt"}, {"libevent", "libevent-LICENSE.txt"},
        {"QR Code Generator", "qrcodegen-LICENSE.txt"},
        {"KDE\u00a0Breeze", "breeze-icons-NOTICE.txt"},
        {"GNU\u00a0LGPL\u00a03.0", "LGPL-3.0.txt"}, {"GNU\u00a0GPL\u00a03.0", "GPL-3.0.txt"}
    };
    const auto addLicense = [&](const QString &label, const QString &path) {
        if (QFileInfo(path).isReadable())
            licenseChoice->addItem(label, path);
    };
    for (const auto &notice : notices) {
        for (const QString &root : docRoots) {
            const QString path = runtime.filePath(root + notice.name);
            if (QFileInfo(path).isReadable()) {
                addLicense(notice.label, path);
                break;
            }
        }
    }
    addLicense("libvips", runtime.filePath("autoprefixer/node_modules/@img/sharp-libvips-linux-x64/README.md"));
    addLicense("libvips", runtime.filePath("autoprefixer/node_modules/@img/sharp-win32-x64/README.md"));
    addLicense("Node.js", runtime.filePath("autoprefixer/Node.js-LICENSE.txt"));
    addLicense("Node.js", runtime.filePath("../licenses/Node.js-LICENSE.txt"));
    for (const QString &component : {QString("autoprefixer"), QString("postcss"), QString("browserslist"), QString("sharp"), QString("svgo")})
        addLicense(component, runtime.filePath("autoprefixer/node_modules/" + component + "/LICENSE"));
    addLicense("Qt\u00a0Base (LGPL\u00a03.0)", runtime.filePath("../licenses/qt6-base/LGPL-3.0-only.txt"));
    const auto updateLicense = [licenseChoice, licenseText] {
        QFile file(licenseChoice->currentData().toString());
        if (file.open(QIODevice::ReadOnly))
            setLicenseText(licenseText, QString::fromUtf8(file.readAll()));
        else
            licenseText->setPlainText("Тексты лицензий доступны в\u00a0документации к\u00a0Swatch.");
    };
    QObject::connect(licenseChoice, &QComboBox::currentIndexChanged, licenses, updateLicense);
    updateLicense();
    tabs->addTab(licenses, "Лицензии");

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    buttons->button(QDialogButtonBox::Close)->setText("Закрыть");
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.exec();
}

class SettingsPage : public QScrollArea
{
public:
    explicit SettingsPage(bool fillHeight, bool compact = false)
        : baseSpacing(compact ? 5 : fillHeight ? 10 : 8), extraSpacing(compact ? 0 : fillHeight ? 6 : 4)
    {
        setFrameShape(QFrame::NoFrame);
        setWidgetResizable(true);
        auto *contents = new QWidget;
        layout = new QVBoxLayout(contents);
        layout->setSpacing(compact ? 8 : 14);
        if (!fillHeight) {
            form = makeForm(contents);
            layout->addStretch(1);
        }
        setWidget(contents);
    }

    QFormLayout *addSection(const QString &title, int stretch)
    {
        auto *section = new QGroupBox(title);
        auto *sectionForm = makeForm(section);
        layout->addWidget(section, stretch);
        return sectionForm;
    }

    QHBoxLayout *addColumns()
    {
        auto *columns = new QHBoxLayout;
        columns->setSpacing(14);
        layout->addLayout(columns, 1);
        return columns;
    }

    void addStretch() { layout->addStretch(1); }

    QFormLayout *form = nullptr;

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        for (auto *entry : forms)
            entry->setVerticalSpacing(baseSpacing);
        const int freeHeight = event->size().height() - widget()->sizeHint().height();
        for (auto *entry : forms)
            entry->setVerticalSpacing(baseSpacing + qBound(0, freeHeight / 32, extraSpacing));
        QScrollArea::resizeEvent(event);
    }

private:
    QFormLayout *makeForm(QWidget *container)
    {
        auto *entry = new QFormLayout;
        entry->setRowWrapPolicy(extraSpacing ? QFormLayout::WrapLongRows : QFormLayout::DontWrapRows);
        entry->setVerticalSpacing(baseSpacing);
        if (container->layout())
            static_cast<QVBoxLayout *>(container->layout())->addLayout(entry);
        else
            container->setLayout(entry);
        forms.append(entry);
        return entry;
    }

    QVBoxLayout *layout;
    QList<QFormLayout *> forms;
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

class SettingsDialog : public QDialog
{
public:
    SettingsDialog(const QString &path, const QString &fallback, const QByteArray &bytes, json_object *config,
                   bool creating = false, const QString &replaceDigest = {})
        : path(path), fallback(fallback), original(bytes), creating(creating), replaceDigest(replaceDigest),
          baseline(nullptr, json_object_put), editSource(bytes)
    {
        auto *outer = new QVBoxLayout(this);
        outer->setContentsMargins(0, 0, 0, 0);
        buildForm(config);
    }

private:
    void buildForm(json_object *config)
    {
        thumbnails.clear();
        const QString project = stringValue(member(config, "name"), fallback);
        setStyleSheet("QGroupBox { font-weight: bold; }");
        setWindowTitle((creating ? QString("Новый проект Swatch — %1") : QString("Настройки Swatch — %1")).arg(project));
        resize(850, 748);
        formBody = new QWidget(this);
        this->layout()->addWidget(formBody);
        auto *layout = new QVBoxLayout(formBody);
        auto *tabs = new QTabWidget;
        layout->addWidget(tabs, 1);

        auto *mainPage = new SettingsPage(true);
        tabs->addTab(mainPage, breezeIcon("code-context"), "Основные");
        auto *general = mainPage->addSection("Общие настройки", 0);
        auto *columns = mainPage->addColumns();
        auto *scssBox = new QGroupBox("Настройки SCSS");
        auto *formatBox = new QGroupBox("Формат CSS");
        columns->addWidget(scssBox, 3);
        columns->addWidget(formatBox, 2);
        auto *build = new QFormLayout(scssBox);
        auto *format = new QFormLayout(formatBox);
        for (auto *form : {build, format}) {
            form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
            form->setVerticalSpacing(10);
        }
        format->setFormAlignment(Qt::AlignLeft | Qt::AlignTop);
        format->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
        format->setRowWrapPolicy(QFormLayout::WrapLongRows);
        name = new QLineEdit(stringValue(member(config, "name")));
        name->setPlaceholderText(fallback);
        general->addRow("Имя проекта", name);
        projectRoot = directoryField(general, "Основная папка проекта",
            stringValue(member(config, "projectRoot"), QDir::toNativeSeparators(QFileInfo(path).absolutePath())), true);
        projectRoot->setToolTip("Папка, от которой отсчитываются пути SCSS, CSS, JavaScript, задач сборки и Live Reload.");
        description = new QLineEdit(stringValue(member(config, "description")));
        general->addRow("Описание проекта", description);
        if (!creating) {
            auto *exportButton = new QPushButton(breezeIcon("document-save"), "Экспорт настроек…");
            exportButton->setToolTip("Сохранить текущие настройки, включая несохранённые правки и команды, в отдельный файл JSON.");
            auto *actions = new QHBoxLayout;
            auto *importButton = new QPushButton(breezeIcon("document-import"), "Импорт настроек…");
            importButton->setToolTip("Загрузить настройки из JSON в редактор без сохранения.");
            actions->addWidget(exportButton);
            actions->addWidget(importButton);
            actions->addStretch();
            general->addRow("", actions);
            connect(exportButton, &QPushButton::clicked, this, [this] { save(false, true); });
            connect(importButton, &QPushButton::clicked, this, [this] { importSettings(); });
        }
        watch = directoryField(build, "Папка SCSS", stringValue(member(config, "watch")));
        watch->setPlaceholderText("Автоматически по входным файлам");
        watch->setToolTip("Необязательная дополнительная папка для общих SCSS-зависимостей. "
                          "Папки всех исходных SCSS из таблицы и их подкаталоги наблюдаются автоматически.");

        scssExclude = listField(build, "Исключённые папки", listText(member(config, "scssExclude")));
        scssExclude->setAccessibleName("Исключённые папки SCSS");
        scssExclude->setPlaceholderText("По одному пути на строку");
        scssExclude->setMaximumHeight(72);
        scssExclude->setToolTip("Папки относительно корня проекта или абсолютные пути. "
                               "Изменения в них и их подкаталогах не запускают сборку SCSS.");
        auto *excludeBrowse = new QPushButton(breezeIcon("folder-open"), "Обзор папок…");
        excludeBrowse->setAccessibleName("Обзор исключённых папок SCSS");
        excludeBrowse->setToolTip("Выбрать папку и добавить её в список исключений");
        auto *excludeActions = new QHBoxLayout;
        excludeActions->addWidget(excludeBrowse);
        excludeActions->addStretch();
        build->addRow("", excludeActions);
        connect(excludeBrowse, &QPushButton::clicked, this, [this] {
            const auto base = projectDirectory();
            const auto chosen = QFileDialog::getExistingDirectory(this, "Исключить папку SCSS", base.absolutePath());
            if (chosen.isEmpty()) return;
            const auto relative = base.relativeFilePath(chosen);
            const auto folder = relative == ".." || relative.startsWith("../") ? chosen : relative;
            if (!scssExclude->toPlainText().split('\n').contains(folder))
                scssExclude->appendPlainText(folder);
        });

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
        targets->setAccessibleName("Файлы сборки");
        build->addRow(targets);
        auto *rowButtons = new QGridLayout;
        auto *add = new QPushButton(breezeIcon("list-add"), "Добавить пару…");
        auto *remove = new QPushButton(breezeIcon("paint-none"), "Удалить пару");
        remove->setEnabled(false);
        rowButtons->addWidget(add, 0, 0);
        rowButtons->addWidget(remove, 0, 1);
        auto *chooseInput = new QPushButton(breezeIcon("document-open"), "Обзор SCSS…");
        auto *chooseOutput = new QPushButton(breezeIcon("document-open"), "Обзор CSS…");
        chooseOutput->setEnabled(false);
        rowButtons->addWidget(chooseInput, 1, 0);
        rowButtons->addWidget(chooseOutput, 1, 1);
        rowButtons->setSpacing(6);
        rowButtons->setColumnStretch(0, 1);
        rowButtons->setColumnStretch(1, 1);
        build->addRow(rowButtons);
        connect(add, &QPushButton::clicked, this, [this] { addTargetDialog(); });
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
        for (auto *spin : {indentWidth, indentTabs})
            spin->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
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
        sourceMap = checkbox(format, "Карта исходников (.css.map)", json_object_get_boolean(member(config, "sourceMap")));

        auto *reload = page(tabs, "Live Reload", "globe");
        auto *options = member(config, "liveReload");
        const bool liveEnabled = json_object_is_type(options, json_type_object);
        auto *liveHeader = new QHBoxLayout;
        live = new QCheckBox("Обновлять страницу после изменений");
        live->setChecked(liveEnabled);
        liveHeader->addWidget(live);
        liveHeader->addStretch();
        auto *modeLabel = new QLabel("При изменении CSS");
        cssMode = new QComboBox;
        cssMode->setAccessibleName(modeLabel->text());
        cssMode->addItem("Автоматически", "auto");
        cssMode->addItem("Только стили", "styles");
        cssMode->addItem("Вся страница", "page");
        cssMode->setCurrentIndex(qMax(0, cssMode->findData(stringValue(member(options, "cssMode"), "auto"))));
        liveHeader->addWidget(modeLabel);
        liveHeader->addWidget(cssMode);
        reload->addRow(liveHeader);
        auto *modeHint = new QLabel;
        modeHint->setWordWrap(true);
        const auto updateHint = [modeHint](int index) {
            modeHint->setText(index == 0 ? "После сборки SCSS обновляются стили, при прямой правке CSS перезагружается страница."
                              : index == 1 ? "При правке CSS и после сборки SCSS обновляются стили. Данные в формах сохраняются."
                                           : "При правке CSS и после сборки SCSS страница перезагружается целиком.");
        };
        connect(cssMode, &QComboBox::currentIndexChanged, this, updateHint);
        updateHint(cssMode->currentIndex());
        reload->addRow(modeHint);
        for (QWidget *field : QList<QWidget *>{modeLabel, cssMode, modeHint}) {
            field->setEnabled(liveEnabled);
            connect(live, &QCheckBox::toggled, field, &QWidget::setEnabled);
        }
        auto *liveFields = new QWidget;
        auto *outer = new QVBoxLayout(liveFields);
        outer->setContentsMargins(0, 0, 0, 0);
        outer->setSpacing(13);
        auto *top = new QHBoxLayout;
        top->setSpacing(16);
        outer->addLayout(top);
        auto section = [](QString title) {
            auto *box = new QGroupBox(title);
            auto *layout = new QFormLayout(box);
            layout->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
            layout->setVerticalSpacing(7);
            return layout;
        };
        auto *liveForm = section("Основной сайт");
        auto *right = section("Предпросмотр");
        top->addWidget(liveForm->parentWidget(), 1);
        top->addWidget(right->parentWidget(), 1);
        auto *full = new QFormLayout;
        full->setVerticalSpacing(11);
        outer->addLayout(full);
        reload->addRow(liveFields);
        liveFields->setEnabled(liveEnabled);
        connect(live, &QCheckBox::toggled, liveFields, &QWidget::setEnabled);
        serverMode = new QComboBox;
        serverMode->addItems({"Прокси", "Встроенный HTTP-сервер"});
        serverMode->setCurrentIndex(member(options, "staticRoot") ? 1 : 0);
        liveForm->addRow("Режим", serverMode);
        const int siteRow = liveForm->rowCount();
        siteRoot = directoryField(liveForm, "Папка сайта", stringValue(member(options, "staticRoot"),
            projectDirectory().exists("www") ? "www" : "."));
        siteRoot->setToolTip("Укажи папку с index.html. Файлы PHP не выполняются.");
        proxy = new QLineEdit(stringValue(member(options, "proxy"), "http://{name}"));
        liveForm->addRow("Адрес сайта", proxy);
        auto *sourceAddress = new BrowserLink("external-link-symbolic");
        sourceAddress->setAccessibleName("Исходный адрес сайта");
        liveForm->addRow(QString(), sourceAddress);
        const auto updateSourceAddress = [this, sourceAddress] {
            const QString project = name->text().isEmpty() ? this->fallback : name->text();
            const QUrl url = sourceSiteUrl(proxy->text(), project);
            sourceAddress->setUrl(url);
            sourceAddress->setToolTip(url.toDisplayString());
        };
        connect(proxy, &QLineEdit::textChanged, sourceAddress, updateSourceAddress);
        connect(name, &QLineEdit::textChanged, sourceAddress, updateSourceAddress);
        updateSourceAddress();
        const auto showMode = [liveForm, siteRow](int mode) {
            liveForm->setRowVisible(siteRow, mode == 1);
            liveForm->setRowVisible(siteRow + 1, mode == 0);
            liveForm->setRowVisible(siteRow + 2, mode == 0);
        };
        connect(serverMode, &QComboBox::currentIndexChanged, this, showMode);
        showMode(serverMode->currentIndex());
        port = new QSpinBox;
        port->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        port->setRange(1, 65535);
        auto *portValue = member(options, "port");
        const auto number = json_object_get_int64(portValue);
        port->setValue(number >= 1 && number <= 65535 ? int(number) : 8088);
        auto *portRow = new QHBoxLayout;
        auto *showAddress = new QPushButton("IP и QR-код…");
        portRow->addWidget(port);
        portRow->addStretch();
        portRow->addWidget(showAddress);
        right->addRow("Локальный порт", portRow);
        connect(showAddress, &QPushButton::clicked, this, [this] {
            showLanPreview(this, port->value());
        });
        auto *localAddress = new BrowserLink("link");
        localAddress->setToolTip("Новый порт начнёт работать после перезапуска Swatch.");
        right->addRow("В браузере", localAddress);
        const auto updateAddress = [localAddress](int value) {
            localAddress->setUrl(QUrl(QStringLiteral("http://localhost:%1").arg(value)));
        };
        connect(port, &QSpinBox::valueChanged, localAddress, updateAddress);
        updateAddress(port->value());
        lan = checkbox(right, "Разрешить предпросмотр в локальной сети", json_object_get_boolean(member(options, "lan")));
        showAddress->setVisible(lan->isChecked());
        connect(lan, &QCheckBox::toggled, showAddress, &QWidget::setVisible);
        addRoutes(full, options);
        liveWatch = directoryField(full, "Папка наблюдения", stringValue(member(options, "watch"), "."));
        auto *lists = new QHBoxLayout;
        lists->setSpacing(16);
        auto makeList = [&](QString label, QString content) {
            auto *column = new QVBoxLayout;
            column->setSpacing(5);
            column->addWidget(new QLabel(label));
            auto *field = new QPlainTextEdit(content);
            field->setAccessibleName(label);
            field->setFixedHeight(field->fontMetrics().lineSpacing() * 8 + 16);
            field->setPlaceholderText("По одному значению на строку");
            column->addWidget(field);
            lists->addLayout(column, 1);
            return field;
        };
        extensions = makeList("Расширения файлов",
            liveEnabled ? listText(member(options, "extensions")) : ".php\n.html\n.htm\n.tpl\n.scss\n.css\n.js\n.mjs");
        ignore = makeList("Исключённые пути", listText(member(options, "ignore")));
        outer->addLayout(lists);

        auto *advancedPage = new SettingsPage(true);
        tabs->addTab(advancedPage, breezeIcon("configure"), "Дополнительно");
        auto *advanced = advancedPage->addSection("Уведомления и трей", 0);
        notifications = checkbox(advanced, "Уведомлять об изменениях файлов",
                                 json_object_get_boolean(member(config, "notifications")));
        const auto *scssOption = member(config, "scssNotifications");
        scssNotifications = checkbox(advanced, "Уведомлять о компиляции SCSS",
                                     scssOption ? json_object_get_boolean(scssOption) : notifications->isChecked());
        const auto *errorOption = member(config, "errorNotifications");
        errorNotifications = checkbox(advanced, "Уведомлять об ошибках",
                                      !errorOption || json_object_get_boolean(errorOption));
        auto *trayValue = member(config, "tray");
        tray = checkbox(advanced, "Показывать значок в системном трее", !trayValue || json_object_get_boolean(trayValue));
        auto *phpLog = advancedPage->addSection("Журнал ошибок PHP", 0);
        phpErrorLog = new QLineEdit(stringValue(member(config, "phpErrorLog")));
        phpErrorLog->setPlaceholderText("Путь к файлу error_log");
        phpErrorLog->setToolTip("Журнал ошибок PHP или Nginx. Относительный путь отсчитывается от основной папки проекта.");
        auto *phpLogRow = new QHBoxLayout;
        auto *browsePhpLog = new QPushButton(breezeIcon("document-open"), "Обзор…");
        phpLogRow->addWidget(phpErrorLog, 1);
        phpLogRow->addWidget(browsePhpLog);
        phpLog->addRow("Файл журнала", phpLogRow);
        connect(browsePhpLog, &QPushButton::clicked, this, [this] {
            const QDir project = projectDirectory();
            const QString selected = QFileDialog::getOpenFileName(this, "Выбрать журнал PHP",
                project.absoluteFilePath(QDir::fromNativeSeparators(phpErrorLog->text())));
            if (!selected.isEmpty()) {
                const QString relative = project.relativeFilePath(selected);
                phpErrorLog->setText(relative.startsWith("../") ? selected : relative);
            }
        });
        auto *history = advancedPage->addSection("Журнал Swatch", 0);
        const auto limits = swatch::LogLimits::from(config);
        auto *historyRow = new QHBoxLayout;
        historyRow->setSpacing(6);
        auto addLimit = [historyRow](const QString &label, int minValue, int maxValue,
                                     int value, const QString &tip) {
            auto *box = new QSpinBox;
            box->setRange(minValue, maxValue);
            box->setValue(value);
            box->setToolTip(tip);
            auto *caption = new QLabel(label);
            caption->setBuddy(box);
            caption->setToolTip(tip);
            historyRow->addWidget(caption);
            historyRow->addWidget(box);
            historyRow->addSpacing(14);
            return box;
        };
        logRows = addLimit("Строк в окне", 100, 50000, limits.rows,
                           "Сколько последних записей оставлять в открытом окне журнала.");
        logRows->setSingleStep(100);
        logSize = addLimit("Размер файла", 1, 100, limits.mib,
                           "При превышении лимита Swatch начинает новый файл журнала проекта.");
        logSize->setSuffix(" МиБ");
        logArchives = addLimit("Архивов", 0, swatch::LogLimits::MaxArchives, limits.archives,
                               "0 — начинать новый файл без сохранения предыдущего. Журналы PHP и Nginx не изменяются.");
        historyRow->addStretch();
        history->addRow(historyRow);
        auto *estimate = new QLabel;
        estimate->setWordWrap(true);
        auto updateEstimate = [this, estimate] {
            estimate->setText(logArchives->value()
                ? QString("Текущий файл и архивы займут до %1 МиБ. При заполнении удаляется самый старый архив.")
                      .arg(logSize->value() * (1 + logArchives->value()))
                : QString("При заполнении файл очищается. Предыдущие архивы будут удалены."));
        };
        connect(logSize, &QSpinBox::valueChanged, estimate, updateEstimate);
        connect(logArchives, &QSpinBox::valueChanged, estimate, updateEstimate);
        updateEstimate();
        history->addRow(estimate);
        auto *sass = advancedPage->addSection("Предупреждения Sass", 0);
        warnings = listField(sass, "Скрывать предупреждения", listText(member(config, "silenceDeprecations")));
        advancedPage->addStretch();
        auto *postPage = new SettingsPage(true, true);
        tabs->addTab(postPage, breezeIcon("view-filter"), "Постобработка");
        auto *postprocess = postPage->addSection("CSS", 0);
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
        browsers->setMaximumHeight(60);
        autoBrowsers->setMaximumHeight(60);
        addJavaScript(postPage->addSection("JavaScript", 0), member(config, "javascript"));
        addImages(page(tabs, "Изображения", "folder-pictures"), config);
        addTasks(postPage->addSection("Задачи сборки", 1), member(config, "tasks"));

        auto *hint = new QLabel(creating ? "После создания проект появится в списке Swatch."
                                        : "Swatch прочитает сохранённые параметры при следующем запуске.");
        hint->setWordWrap(true);
        layout->addWidget(hint);
        auto *buttons = new QHBoxLayout;
        auto *help = new QPushButton("Справка");
        help->setIcon(breezeIcon("help-about"));
        help->setShortcut(QKeySequence(Qt::Key_F1));
        help->setToolTip("Справка по текущей вкладке (F1)");
        buttons->addWidget(help);
        connect(help, &QPushButton::clicked, this, [this, tabs] {
            showSettingsHelp(this, tabs->tabText(tabs->currentIndex()));
        });
        buttons->addStretch();
        if (!creating) {
            auto *newProject = new QPushButton(breezeIcon("folder-new"), "Новый проект…");
            buttons->addWidget(newProject);
            connect(newProject, &QPushButton::clicked, this, [this] {
                if (!QProcess::startDetached(applicationFile("swatch"), {"--new-project"},
                                             QFileInfo(this->path).absolutePath()))
                    showError("Не удалось открыть мастер создания проекта.");
            });
        }
        auto *saveButton = new QPushButton(breezeIcon(creating ? "folder-new" : "document-save"),
                                           creating ? "Создать проект" : "Сохранить");
        buttons->addWidget(saveButton);
        connect(saveButton, &QPushButton::clicked, this, [this] { save(); });
        if (!creating) {
            auto *saveAndRestart = new QPushButton(breezeIcon("view-refresh"), "Сохранить и перезапустить");
            buttons->addWidget(saveAndRestart);
            connect(saveAndRestart, &QPushButton::clicked, this, [this] { save(true); });
        }
        auto *cancel = new QPushButton(breezeIcon("window-close"), "Отмена");
        buttons->addWidget(cancel);
        connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
        layout->addLayout(buttons);
        saveButton->setDefault(true);
        resize(qMax(this->width(), tabs->tabBar()->sizeHint().width() + 48), height());
        const int available = screen()->availableGeometry().height() - 52;
        const int needed = postPage->widget()->minimumSizeHint().height() +
            layout->sizeHint().height() - tabs->sizeHint().height() + tabs->tabBar()->sizeHint().height() + 18;
        resize(this->width(), qMin(available, qMax(height(), needed)));
        baseline = values();
    }

private:
    QFormLayout *page(QTabWidget *tabs, const QString &title, const QString &icon)
    {
        auto *scroll = new SettingsPage(false);
        tabs->addTab(scroll, breezeIcon(icon), title);
        return scroll->form;
    }

    QDir projectDirectory() const
    {
        const auto base = QFileInfo(path).dir();
        return QDir(base.absoluteFilePath(QDir::fromNativeSeparators(projectRoot->text())));
    }

    enum RouteColumn { RoutePath, RouteTarget, RouteMode };

    bool routeIsProxy(int row) const
    {
        auto *cell = routes->cellWidget(row, RouteMode);
        auto *mode = cell ? cell->findChild<QComboBox *>() : nullptr;
        return mode && mode->currentIndex() == 1;
    }

    void addRoutes(QFormLayout *form, json_object *options)
    {
        routes = new QTableWidget(0, 3);
        routes->setHorizontalHeaderLabels({"Путь на сайте", "Папка или адрес сервера", "Обработка"});
        routes->horizontalHeader()->setSectionResizeMode(RouteTarget, QHeaderView::Stretch);
        routes->setColumnWidth(RoutePath, 200);
        routes->setColumnWidth(RouteMode, 220);
        routes->verticalHeader()->hide();
        routes->setSelectionBehavior(QAbstractItemView::SelectRows);
        routes->setSelectionMode(QAbstractItemView::SingleSelection);
        routes->setFixedHeight(routes->horizontalHeader()->sizeHint().height() +
                               2 * routes->verticalHeader()->defaultSectionSize() + 4);
        auto *area = new QVBoxLayout;
        auto *buttons = new QHBoxLayout;
        auto *add = new QPushButton(breezeIcon("list-add"), "Добавить раздел");
        auto *menu = new QMenu(add);
        add->setMenu(menu);
        auto *browse = new QPushButton(breezeIcon("folder-open"), "Выбрать папку…");
        auto *remove = new QPushButton(breezeIcon("paint-none"), "Удалить");
        for (auto *button : {add, browse, remove}) buttons->addWidget(button);
        buttons->addStretch();
        area->setSpacing(5);
        buttons->setSpacing(6);
        auto *hint = new QLabel("Остальные адреса обрабатывает основной сайт.");
        hint->setWordWrap(true);
        auto *title = new QHBoxLayout;
        title->addWidget(new QLabel("<b>Разделы сайта</b>"));
        title->addSpacing(12);
        title->addWidget(hint, 1);
        area->addLayout(title);
        area->addWidget(routes);
        area->addLayout(buttons);
        form->addRow(area);
        const auto selection = [this, browse, remove] {
            int row = routes->currentRow();
            browse->setEnabled(row >= 0 && !routeIsProxy(row));
            remove->setEnabled(row >= 0);
        };
        const auto append = [this, selection](const QString &prefix, const QString &source, bool remote) {
            int row = routes->rowCount();
            routes->insertRow(row);
            routes->setItem(row, RoutePath, new QTableWidgetItem(prefix));
            auto *mode = new QComboBox;
            mode->setStyleSheet("QComboBox { padding: 2px 20px 2px 10px; }"
                                "QComboBox QAbstractItemView::item { padding: 4px 10px; }");
            mode->addItems({"Встроенный сервер", "Прокси"});
            mode->setCurrentIndex(remote ? 1 : 0);
            routes->setColumnWidth(RouteMode, qMax(220, mode->sizeHint().width() + 16));
            auto *cell = new QWidget;
            auto *padding = new QHBoxLayout(cell);
            padding->setContentsMargins(4, 2, 4, 2);
            padding->addWidget(mode);
            const int height = qMax(routes->verticalHeader()->defaultSectionSize(), mode->sizeHint().height() + 4);
            routes->setRowHeight(row, height);
            routes->setFixedHeight(routes->horizontalHeader()->sizeHint().height() + 2 * height + 4);
            routes->setCellWidget(row, RouteMode, cell);
            auto *target = new QTableWidgetItem(source);
            target->setToolTip("Встроенный сервер открывает файлы из папки. Прокси передаёт полный путь на указанный сервер.");
            routes->setItem(row, RouteTarget, target);
            connect(mode, &QComboBox::currentIndexChanged, this, [this, target, selection](int index) {
                // Preserve each value while switching modes in the editor.
                target->setData(Qt::UserRole + 1 - index, target->text());
                target->setText(target->data(Qt::UserRole + index).toString());
                routes->setCurrentCell(target->row(), RouteTarget);
                selection();
            });
        };
        for (bool remote : {false, true}) {
            auto *entries = member(options, remote ? "proxyRoutes" : "staticRoutes");
            if (!json_object_is_type(entries, json_type_object)) continue;
            json_object_object_foreach(entries, key, value) {
                append(QString::fromUtf8(key), stringValue(value), remote);
            }
        }
        connect(routes, &QTableWidget::currentCellChanged, this, selection);
        selection();
        const auto choose = [this, append](bool adding) {
            const QDir base = projectDirectory();
            int row = routes->currentRow();
            if (!adding && (row < 0 || routeIsProxy(row))) return;
            const QString start = adding ? base.path() : base.absoluteFilePath(routes->item(row, RouteTarget)->text());
            const QString path = QFileDialog::getExistingDirectory(this, "Папка раздела", start);
            if (path.isEmpty()) return;
            const QString relative = base.relativeFilePath(path);
            const QString folder = relative == ".." || relative.startsWith("../") ? path : relative;
            if (adding) {
                append("/" + QDir(path).dirName() + "/", folder, false);
                row = routes->rowCount() - 1;
                routes->setCurrentCell(row, RoutePath);
                routes->editItem(routes->item(row, RoutePath));
            } else {
                routes->item(row, RouteTarget)->setText(folder);
            }
        };
        menu->addAction("Встроенный сервер…", this, [choose] { choose(true); });
        menu->addAction("Прокси…", this, [this, append] {
            append("/", "http://", true);
            const int row = routes->rowCount() - 1;
            routes->setCurrentCell(row, RoutePath);
            routes->editItem(routes->item(row, RoutePath));
        });
        connect(browse, &QPushButton::clicked, this, [choose] { choose(false); });
        connect(remove, &QPushButton::clicked, this, [this, selection] {
            routes->removeRow(routes->currentRow());
            selection();
        });
    }

    QLineEdit *directoryField(QFormLayout *form, const QString &label, const QString &value, bool root = false)
    {
        auto *field = new QLineEdit(value);
        auto *button = new QPushButton(breezeIcon("folder-open"), "Обзор…");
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

    void editImageCase(QTableWidgetItem *item, QPushButton *button)
    {
        QDialog dialog(this);
        dialog.setWindowTitle("Преобразование регистра");
        auto *layout = new QVBoxLayout(&dialog);
        auto *folder = new QLabel("Папка в проекте — " + item->text());
        folder->setTextFormat(Qt::PlainText);
        layout->addWidget(folder);
        auto *columns = new QHBoxLayout;
        layout->addLayout(columns);
        auto config = parseConfig(item->data(Qt::UserRole).toByteArray());
        const QStringList modes = {"keep", "lower", "upper", "first", "words"};
        const QStringList labels = {"Не менять", "все строчные", "ВСЕ ПРОПИСНЫЕ",
                                    "Первая прописная", "Каждое Слово С Прописной"};
        auto column = [&](QString label, const char *field, int count) {
            auto *box = new QGroupBox(label);
            auto *choices = new QVBoxLayout(box);
            auto *group = new QButtonGroup(box);
            for (int i = 0; i < count; i++) {
                auto *option = new QRadioButton(labels.at(i));
                choices->addWidget(option);
                group->addButton(option, i);
            }
            choices->addStretch();
            int index = modes.indexOf(stringValue(member(config.get(), field)));
            group->button(index < 0 || index >= count ? 0 : index)->setChecked(true);
            columns->addWidget(box, 1);
            return group;
        };
        auto *name = column("Имя файла", "name", 5);
        auto *ext = column("Расширение", "extension", 4);
        auto *mixed = new QCheckBox("Не менять имена со смешанным регистром");
        mixed->setChecked(json_object_get_boolean(member(config.get(), "skipMixed")));
        layout->addWidget(mixed);
        auto *form = new QFormLayout;
        layout->addLayout(form);
        auto *separators = new QLineEdit(stringValue(member(config.get(), "separators"), " -_."));
        form->addRow("Разделители слов", separators);
        auto *sample = new QLineEdit("Castle_Roland-02.JPG");
        form->addRow("Пример", sample);
        auto *result = new QLineEdit;
        result->setReadOnly(true);
        form->addRow("Результат", result);
        auto *hint = new QLabel("Меняются только имена в папке результата. Исходники и имена папок сохраняются.");
        hint->setWordWrap(true);
        layout->addWidget(hint);
        auto update = [&] {
            separators->setEnabled(name->checkedId() == 4);
            auto convert = [&](QString text, int mode) {
                if (mode == 0 || (mixed->isChecked() && text != text.toUpper() && text != text.toLower()))
                    return text;
                if (mode == 2) return text.toUpper();
                text = text.toLower();
                if (mode == 1) return text;
                QString out;
                bool start = true;
                for (QChar ch : text) {
                    out += start ? QString(ch).toUpper() : QString(ch);
                    start = mode == 4 && separators->text().contains(ch);
                }
                return out;
            };
            const auto text = sample->text();
            int dot = text.lastIndexOf('.');
            result->setText(dot > 0 ? convert(text.left(dot), name->checkedId()) + "." +
                            convert(text.mid(dot + 1), ext->checkedId()) : convert(text, name->checkedId()));
        };
        for (auto *group : {name, ext})
            connect(group, &QButtonGroup::idClicked, &dialog, update);
        for (auto *field : {sample, separators})
            connect(field, &QLineEdit::textChanged, &dialog, update);
        connect(mixed, &QCheckBox::toggled, &dialog, update);
        update();
        auto *actions = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        actions->button(QDialogButtonBox::Ok)->setText("Применить");
        actions->button(QDialogButtonBox::Cancel)->setText("Отмена");
        layout->addWidget(actions);
        connect(actions, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(actions, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        dialog.resize(510, dialog.sizeHint().height());
        if (dialog.exec() != QDialog::Accepted) return;
        if (!name->checkedId() && !ext->checkedId()) {
            item->setData(Qt::UserRole, {});
            button->setText("Не менять…");
            return;
        }
        Json rule(json_object_new_object(), json_object_put);
        json_object_object_add(rule.get(), "name", jsonString(modes.at(name->checkedId())));
        json_object_object_add(rule.get(), "extension", jsonString(modes.at(ext->checkedId())));
        json_object_object_add(rule.get(), "skipMixed", json_object_new_boolean(mixed->isChecked()));
        json_object_object_add(rule.get(), "separators", jsonString(separators->text()));
        item->setData(Qt::UserRole, QByteArray(json_object_to_json_string(rule.get())));
        button->setText("Настроено…");
    }

    void addImagePermissions(QFormLayout *fields, json_object *options)
    {
        auto *hint = new QLabel("<b>Правила для папок</b><br>Флажок разрешает конвертацию. Регистр настраивается отдельно. Подпапки не наследуют правила.");
        hint->setWordWrap(true);
        fields->addRow(hint);
        imageRules = new QTableWidget(0, 4);
        imageRules->setHorizontalHeaderLabels({"Конвертация", "Папка в проекте", "Формат копии", "Регистр"});
        imageRules->verticalHeader()->hide();
        imageRules->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
        imageRules->setColumnWidth(0, 100);
        imageRules->setColumnWidth(2, 180);
        imageRules->setColumnWidth(3, 150);
        imageRules->setSelectionBehavior(QAbstractItemView::SelectRows);
        imageRules->setSelectionMode(QAbstractItemView::SingleSelection);
        imageRules->setFixedHeight(imageRules->horizontalHeader()->sizeHint().height() +
                                   2 * imageRules->verticalHeader()->defaultSectionSize() + 5);
        fields->addRow(imageRules);
        const auto append = [this](const QString &folder, const QString &format, json_object *rule = nullptr) {
            int row = imageRules->rowCount();
            imageRules->insertRow(row);
            auto *item = new QTableWidgetItem(folder);
            item->setFlags(Qt::ItemIsSelectable | Qt::ItemIsEnabled);
            imageRules->setItem(row, 1, item);
            auto *allow = new QCheckBox;
            allow->setStyleSheet("QCheckBox { padding-left: 40px; }");
            allow->setAccessibleName("Разрешить конвертацию в папке " + folder);
            auto *mode = new QComboBox;
            mode->addItem("WebP", "webp");
            mode->addItem("WebP без потерь", "webp-lossless");
            mode->addItem("AVIF", "avif");
            const int index = mode->findData(format);
            mode->setCurrentIndex(qMax(0, index));
            allow->setChecked(index >= 0);
            mode->setEnabled(allow->isChecked());
            connect(allow, &QCheckBox::toggled, mode, &QWidget::setEnabled);
            imageRules->setCellWidget(row, 0, allow);
            imageRules->setCellWidget(row, 2, mode);
            auto *edit = new QPushButton(rule ? "Настроено…" : "Не менять…");
            if (rule) item->setData(Qt::UserRole, QByteArray(json_object_to_json_string(rule)));
            imageRules->setCellWidget(row, 3, edit);
            connect(edit, &QPushButton::clicked, this, [this, item, edit] {
                imageRules->setCurrentCell(item->row(), 1);
                editImageCase(item, edit);
            });
        };
        auto *cases = member(options, "caseFolders");
        auto *rules = member(options, "convertFolders");
        if (json_object_is_type(rules, json_type_object)) {
            json_object_object_foreach(rules, path, value) {
                append(QString::fromUtf8(path), stringValue(value), member(cases, path));
            }
        }
        if (json_object_is_type(cases, json_type_object)) {
            json_object_object_foreach(cases, path, rule) {
                if (!member(rules, path)) append(QString::fromUtf8(path), {}, rule);
            }
        }
        auto *buttons = new QHBoxLayout;
        auto *add = new QPushButton(breezeIcon("folder-open"), "Добавить папку…");
        auto *remove = new QPushButton(breezeIcon("paint-none"), "Удалить");
        auto *changeCase = new QPushButton(breezeIcon("configure"), "Изменить регистр…");
        changeCase->setToolTip("Настроить регистр имени и расширения для выбранной папки");
        buttons->addWidget(add);
        buttons->addWidget(changeCase);
        buttons->addWidget(remove);
        buttons->addStretch();
        fields->addRow(buttons);
        const auto updateSelection = [remove, changeCase](int row) {
            remove->setEnabled(row >= 0);
            changeCase->setEnabled(row >= 0);
        };
        connect(imageRules, &QTableWidget::currentCellChanged, this, updateSelection);
        if (imageRules->rowCount()) imageRules->setCurrentCell(0, 1);
        updateSelection(imageRules->currentRow());
        connect(changeCase, &QPushButton::clicked, this, [this] {
            const int row = imageRules->currentRow();
            if (row < 0) return;
            if (auto *edit = qobject_cast<QPushButton *>(imageRules->cellWidget(row, 3)))
                edit->click();
        });
        connect(remove, &QPushButton::clicked, this, [this] { imageRules->removeRow(imageRules->currentRow()); });
        connect(add, &QPushButton::clicked, this, [this, append] {
            const QDir base = projectDirectory();
            const QDir source(base.absoluteFilePath(QDir::fromNativeSeparators(imageInput->text().trimmed())));
            const auto path = QFileDialog::getExistingDirectory(this, "Выбери папку с исходными изображениями", source.absolutePath());
            if (path.isEmpty()) return;
            const QString relative = source.relativeFilePath(path);
            if (relative == ".." || relative.startsWith("../") || QDir::isAbsolutePath(relative)) {
                showError("Выбери исходную папку или одну из её подпапок.");
                return;
            }
            const QString folder = base.relativeFilePath(path);
            int row = 0;
            while (row < imageRules->rowCount() && imageRules->item(row, 1)->text() != folder) ++row;
            if (row == imageRules->rowCount()) append(folder, {});
            imageRules->setCurrentCell(row, 1);
        });
        for (auto *field : {projectRoot, imageInput})
            connect(field, &QLineEdit::textChanged, this, [this] { imageRules->setRowCount(0); });
    }

    void runImages()
    {
        if ((removeStale->isChecked() || removeRenamed->isChecked() || removeMissing->isChecked()) &&
            QMessageBox::question(this, "Обработка изображений",
                "Включена очистка. После успешной обработки Swatch удалит устаревшие копии "
                "по выбранным правилам. Продолжить?", QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No) != QMessageBox::Yes)
            return;

        // Isolate the current image settings from unrelated edits and user tasks.
        const Json current = values();
        Json job(json_object_new_object(), json_object_put);
        json_object_object_add(job.get(), "projectRoot", jsonString(projectDirectory().absolutePath()));
        json_object_object_add(job.get(), "images", json_object_get(member(current.get(), "images")));
        json_object_object_add(job.get(), "liveReload", json_object_new_boolean(false));
        json_object_object_add(job.get(), "tray", json_object_new_boolean(false));
        for (auto key : {"logMaxRows", "logMaxMiB", "logArchives"})
            json_object_object_add(job.get(), key, json_object_get(member(current.get(), key)));
        const QByteArray data(json_object_to_json_string_ext(job.get(), JSON_C_TO_STRING_PLAIN));
        QTemporaryFile config(QDir::temp().filePath("swatch-images-XXXXXX.json"));
        if (!config.open() || config.write(data) != data.size() || !config.flush()) {
            showError("Не удалось подготовить настройки обработки. " + config.errorString());
            return;
        }
        config.close();

        // Closing the window mid-write would interrupt updates to the image cache.
        struct RunDialog : QDialog {
            using QDialog::QDialog;
            bool running = true;
            void reject() override { if (!running) QDialog::reject(); }
        } dialog(this);
        dialog.setWindowTitle("Обработка изображений");
        dialog.resize(580, 260);
        auto *layout = new QVBoxLayout(&dialog);
        auto *status = new QLabel("Обрабатываю изображения…");
        layout->addWidget(status);
        auto *output = new QPlainTextEdit;
        output->setReadOnly(true);
        layout->addWidget(output);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
        buttons->button(QDialogButtonBox::Close)->setText("Закрыть");
        buttons->setEnabled(false);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        QProcess process;
        hideConsoleWindow(process);
        auto environment = QProcessEnvironment::systemEnvironment();
        const QFileInfo project(path);
        environment.insert("SWATCH_IMAGE_PROJECT", project.exists() ? project.canonicalFilePath() : project.absoluteFilePath());
        process.setProcessEnvironment(environment);
        process.setProcessChannelMode(QProcess::MergedChannels);
        auto finish = [&](bool ok) {
            dialog.running = false;
            buttons->setEnabled(true);
            status->setText(ok ? "Обработка завершена" : "Ошибка обработки изображений");
            output->setPlainText(QString::fromUtf8(process.readAll()).trimmed());
            if (!ok && output->toPlainText().isEmpty()) output->setPlainText(process.errorString());
        };
        connect(&process, &QProcess::errorOccurred, &dialog, [&](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) finish(false);
        });
        connect(&process, &QProcess::finished, &dialog, [&](int code, QProcess::ExitStatus exit) {
            finish(exit == QProcess::NormalExit && code == 0);
        });
        process.start(applicationFile("swatch"), {"--task", "images", "--config", config.fileName()});
        dialog.exec();
    }

    void previewImages()
    {
        const Json current = values();
        const QByteArray data(json_object_to_json_string_ext(member(current.get(), "images"), JSON_C_TO_STRING_PLAIN));
        QDialog dialog(this);
        dialog.setWindowTitle("План обработки изображений");
        dialog.resize(790, 530);
        auto *layout = new QVBoxLayout(&dialog);
        auto *status = new QLabel("Проверяю файлы…");
        status->setTextFormat(Qt::PlainText);
        status->setWordWrap(true);
        layout->addWidget(status);
        auto *search = new QLineEdit;
        search->setPlaceholderText("Поиск по действию, имени или причине");
        search->setClearButtonEnabled(true);
        layout->addWidget(search);
        auto *table = new QTableWidget(0, 3);
        table->setHorizontalHeaderLabels({"Действие", "Файл в папке результата", "Исходник или причина"});
        table->verticalHeader()->hide();
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setAlternatingRowColors(true);
        table->setColumnWidth(0, 110);
        table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
        table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
        layout->addWidget(table);
        auto *hint = new QLabel("Проверка не записывает файлы. При обработке Swatch заново проверит изменения.");
        hint->setWordWrap(true);
        layout->addWidget(hint);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
        buttons->button(QDialogButtonBox::Close)->setText("Закрыть");
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        layout->addWidget(buttons);
        search->setEnabled(false);
        connect(search, &QLineEdit::textChanged, &dialog, [table](const QString &query) {
            for (int row = 0; row < table->rowCount(); ++row) {
                bool match = false;
                for (int col = 0; col < 3; ++col)
                    match |= table->item(row, col)->text().contains(query, Qt::CaseInsensitive);
                table->setRowHidden(row, !match);
            }
        });
        QProcess process;
        process.setWorkingDirectory(projectDirectory().absolutePath());
        connect(&process, &QProcess::errorOccurred, &dialog, [&](QProcess::ProcessError) {
            status->setText("Не удалось проверить файлы. " + process.errorString());
        });
        connect(&process, &QProcess::finished, &dialog, [&](int code, QProcess::ExitStatus exit) {
            if (code || exit != QProcess::NormalExit) {
                status->setText("Проверка не завершена. " + QString::fromUtf8(process.readAllStandardError()).trimmed());
                return;
            }
            QMap<QString, int> counts;
            for (const auto &line : process.readAllStandardOutput().split('\n')) {
                if (line.trimmed().isEmpty()) continue;
                const auto values = QJsonDocument::fromJson(line).array();
                if (values.size() != 3) {
                    status->setText("Не удалось прочитать план обработки.");
                    return;
                }
                const int row = table->rowCount();
                table->insertRow(row);
                ++counts[values.at(0).toString()];
                for (int col = 0; col < 3; ++col) {
                    auto *item = new QTableWidgetItem(values.at(col).toString());
                    item->setToolTip(item->text().toHtmlEscaped());
                    table->setItem(row, col, item);
                }
            }
            QStringList summary;
            for (const auto &action : {"Создать", "Обновить", "Удалить", "Сохранить", "Ошибка"})
                if (counts.value(action)) summary << QString("%1 — %2").arg(action).arg(counts.value(action));
            status->setText(summary.isEmpty() ? "Изменений нет" : summary.join("     "));
            if (counts.value("Ошибка")) hint->setText("Проверка не записывает файлы. При ошибках очистка не выполняется.");
            table->horizontalHeader()->setSortIndicator(-1, Qt::AscendingOrder);
            table->setSortingEnabled(true);
            search->setEnabled(table->rowCount() > 0);
        });
        auto node = applicationFile("autoprefixer/node");
#ifndef Q_OS_WIN
        if (!QFileInfo(node).isExecutable()) node = QStandardPaths::findExecutable("node");
#endif
        process.start(node, {QCoreApplication::applicationDirPath() + "/autoprefixer/images.cjs", "--preview"});
        process.write(data);
        process.closeWriteChannel();
        dialog.exec();
        if (process.state() != QProcess::NotRunning) {
            process.kill();
            process.waitForFinished();
        }
    }

    void updateThumbnails()
    {
        QStringList sizes;
        for (const auto &rule : thumbnails) sizes << QString::number(rule.first);
        imageThumb->setText(sizes.isEmpty() ? "Настроить…" :
            sizes.size() <= 3 ? sizes.join(", ") + " px…" : QString("Размеров — %1…").arg(sizes.size()));
        imageThumb->setToolTip("Размеры по длинной стороне и суффиксы файлов");
    }

    void editThumbnails()
    {
        QDialog dialog(this);
        dialog.setWindowTitle("Миниатюры");
        dialog.resize(570, 350);
        auto *layout = new QVBoxLayout(&dialog);
        layout->addWidget(new QLabel("Размер по длинной стороне. Маленькие изображения не увеличиваются."));
        auto *table = new QTableWidget(0, 3);
        table->setHorizontalHeaderLabels({"Размер", "Суффикс", "Пример имени"});
        table->setColumnWidth(0, 130);
        table->setColumnWidth(1, 150);
        table->horizontalHeader()->setStretchLastSection(true);
        table->verticalHeader()->hide();
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setSelectionMode(QAbstractItemView::SingleSelection);
        layout->addWidget(table);
        auto append = [table](int size, const QString &suffix) {
            int row = table->rowCount();
            table->insertRow(row);
            auto *pixels = new QSpinBox;
            pixels->setRange(1, 16384);
            pixels->setSuffix(" пикс.");
            pixels->setValue(size);
            auto *tag = new QLineEdit(suffix);
            auto *name = new QTableWidgetItem("Photo" + suffix + ".jpg");
            name->setFlags(Qt::ItemIsSelectable | Qt::ItemIsEnabled);
            table->setCellWidget(row, 0, pixels);
            table->setCellWidget(row, 1, tag);
            table->setItem(row, 2, name);
            connect(tag, &QLineEdit::textChanged, tag, [name](const QString &text) {
                name->setText("Photo" + text + ".jpg");
            });
            table->setCurrentCell(row, 1);
        };
        auto *actions = new QHBoxLayout;
        auto *add = new QPushButton(breezeIcon("list-add"), "Добавить размер");
        auto *remove = new QPushButton(breezeIcon("paint-none"), "Удалить");
        actions->addWidget(add);
        actions->addWidget(remove);
        actions->addStretch();
        layout->addLayout(actions);
        remove->setEnabled(false);
        connect(table, &QTableWidget::currentCellChanged, &dialog, [remove](int row) { remove->setEnabled(row >= 0); });
        for (const auto &rule : thumbnails) append(rule.first, rule.second);
        connect(add, &QPushButton::clicked, &dialog, [=] {
            int size = 160;
            QSet<QString> used;
            for (int i = 0; i < table->rowCount(); ++i) {
                used.insert(qobject_cast<QLineEdit *>(table->cellWidget(i, 1))->text());
                size = qMax(size, qMin(16384, 2 * qobject_cast<QSpinBox *>(table->cellWidget(i, 0))->value()));
            }
            QString suffix = used.isEmpty() ? "-thumb" : "-" + QString::number(size);
            const auto base = suffix;
            for (int n = 2; used.contains(suffix); ++n) suffix = base + "-" + QString::number(n);
            append(size, suffix);
        });
        connect(remove, &QPushButton::clicked, &dialog, [table] { table->removeRow(table->currentRow()); });
        auto *hint = new QLabel("Допустимы буквы, цифры, дефис и подчёркивание. Чтобы отключить миниатюры, удали все строки.");
        hint->setWordWrap(true);
        layout->addWidget(hint);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        buttons->button(QDialogButtonBox::Ok)->setText("Применить");
        buttons->button(QDialogButtonBox::Cancel)->setText("Отмена");
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
            const QRegularExpression pattern(R"(^[-_\p{L}\p{N}]{1,40}$)");
            decltype(thumbnails) edited;
            QSet<QString> used;
            for (int i = 0; i < table->rowCount(); ++i) {
                const auto tag = qobject_cast<QLineEdit *>(table->cellWidget(i, 1))->text();
                if (!pattern.match(tag).hasMatch() || used.contains(tag.toLower())) {
                    table->setCurrentCell(i, 1);
                    hint->setText("Укажи уникальный суффикс от 1 до 40 знаков. Разрешены буквы, цифры, дефис и подчёркивание.");
                    return;
                }
                used.insert(tag.toLower());
                edited.append(qMakePair(qobject_cast<QSpinBox *>(table->cellWidget(i, 0))->value(), tag));
            }
            thumbnails = edited;
            updateThumbnails();
            dialog.accept();
        });
        layout->addWidget(buttons);
        dialog.exec();
    }

    void addImages(QFormLayout *form, json_object *config)
    {
        auto *options = member(config, "images");
        const bool enabled = options != nullptr;
        if (!enabled) options = member(config, "disabledImages");
        auto *head = new QHBoxLayout;
        imagesEnabled = new QCheckBox("Обрабатывать изображения");
        imagesEnabled->setChecked(enabled);
        imagesEnabled->setToolTip("При отключении параметры сохраняются в проекте.");
        head->addWidget(imagesEnabled);
        head->addStretch();
        auto *preview = new QPushButton("Показать план…");
        preview->setEnabled(imagesEnabled->isChecked());
        connect(imagesEnabled, &QCheckBox::toggled, preview, &QWidget::setEnabled);
        connect(preview, &QPushButton::clicked, this, &SettingsDialog::previewImages);
        head->addWidget(preview);
        auto *run = new QPushButton("Обработать сейчас");
        run->setAutoDefault(false);
        run->setToolTip("Разовая обработка с текущими настройками без сохранения и перезапуска проекта");
        run->setEnabled(imagesEnabled->isChecked());
        connect(imagesEnabled, &QCheckBox::toggled, run, &QWidget::setEnabled);
        connect(run, &QPushButton::clicked, this, &SettingsDialog::runImages);
        head->addWidget(run);
        form->addRow(head);
        auto *body = new QWidget;
        auto *fields = new QFormLayout(body);
        fields->setContentsMargins(0, 0, 0, 0);
        fields->setVerticalSpacing(6);
        form->addRow(body);
        connect(imagesEnabled, &QCheckBox::toggled, body, &QWidget::setEnabled);
        body->setEnabled(imagesEnabled->isChecked());
        imageInput = directoryField(fields, "Исходная папка", stringValue(member(options, "input"), "images"));
        imageOutput = directoryField(fields, "Папка результата", stringValue(member(options, "output"), "www/img"));
        auto *sizes = new QGridLayout;
        sizes->setHorizontalSpacing(10);
        auto spin = [options, sizes](int col, QString label, const char *key, int fallback, QString zero) {
            auto *field = new QSpinBox;
            field->setRange(zero.isEmpty() ? 1 : 0, zero.isEmpty() ? 100 : 16384);
            field->setSuffix(zero.isEmpty() ? " %" : " пикс.");
            field->setSpecialValueText(zero);
            field->setValue(member(options, key) ? json_object_get_int(member(options, key)) : fallback);
            field->setAccessibleName(label);
            sizes->addWidget(new QLabel(label), 0, col);
            sizes->addWidget(field, 1, col);
            sizes->setColumnStretch(col, 1);
            return field;
        };
        imageQuality = spin(0, "Качество", "quality", 82, {});
        imageWidth = spin(1, "Макс. ширина", "width", 0, "Без ограничения");
        imageHeight = spin(2, "Макс. высота", "height", 0, "Без ограничения");
        imageThumb = new QPushButton;
        imageThumb->setAccessibleName("Миниатюры");
        sizes->addWidget(new QLabel("Миниатюры"), 0, 3);
        sizes->addWidget(imageThumb, 1, 3);
        sizes->setColumnStretch(3, 1);
        auto *rules = member(options, "thumbnails");
        if (json_object_is_type(rules, json_type_array)) {
            for (size_t i = 0; i < json_object_array_length(rules); ++i) {
                auto *rule = json_object_array_get_idx(rules, i);
                thumbnails.append(qMakePair(json_object_get_int(member(rule, "size")), stringValue(member(rule, "suffix"))));
            }
        } else if (int size = json_object_get_int(member(options, "thumbnail"))) {
            thumbnails.append(qMakePair(size, QString("-thumb")));
        }
        updateThumbnails();
        connect(imageThumb, &QPushButton::clicked, this, &SettingsDialog::editThumbnails);
        fields->addRow(sizes);
        imageExclude = listField(fields, "Исключённые пути", listText(member(options, "exclude")));
        imageExclude->setMaximumHeight(50);
        imageExclude->setPlaceholderText("Относительно исходной папки, по одному пути на строку");
        optimizeSvg = checkbox(fields, "Оптимизировать SVG без миниатюр и смены формата",
                               json_object_get_boolean(member(options, "optimizeSvg")));
        addImagePermissions(fields, options);
        fields->addRow(new QLabel("<b>Очистка после успешной обработки</b>"));
        auto cleanup = [fields, options](const char *key, const QString &label) {
            auto *field = new QCheckBox(label);
            auto *value = member(options, key);
            field->setChecked(json_object_is_type(value, json_type_boolean) && json_object_get_boolean(value));
            fields->addRow(field);
            return field;
        };
        removeStale = cleanup("removeStale", "Удалять копии отключённых форматов и ненужные миниатюры");
        removeRenamed = cleanup("removeRenamed", "Удалять прежние результаты после смены регистра");
        removeMissing = cleanup("removeMissing", "Удалять дополнительные копии и миниатюры исчезнувших исходников");
        auto *note = new QLabel("Исходники и ручные правки сохраняются. Ссылки в БД и коде сайта не проверяются.");
        note->setWordWrap(true);
        fields->addRow(note);
        for (auto *field : {projectRoot, imageInput, imageOutput})
            connect(field, &QLineEdit::textChanged, this, [this] {
                for (auto *flag : {removeStale, removeRenamed, removeMissing}) flag->setChecked(false);
            });
        imageWatch = checkbox(fields, "Обрабатывать при запуске и изменении файлов",
                              !member(options, "watch") || json_object_get_boolean(member(options, "watch")));
    }

    void addJavaScript(QFormLayout *form, json_object *js)
    {
        jsEnabled = checkbox(form, "Собирать JavaScript через esbuild", js != nullptr);
        jsEnabled->setToolTip("При отключении раздел javascript удаляется из swatch.json после сохранения.");
        const auto fileRow = [this, form, js](const QString &label, bool output) {
            auto *row = new QHBoxLayout;
            auto *field = new QLineEdit(stringValue(member(js, output ? "output" : "entry")));
            field->setPlaceholderText(output ? "www/assets/js/bundle.js" : "assets/js/main.js");
            auto *browse = new QPushButton(breezeIcon("document-open"), "Обзор…");
            row->addWidget(field);
            row->addWidget(browse);
            form->addRow(label, row);
            connect(browse, &QPushButton::clicked, this, [this, output, field, label] {
                const auto root = projectDirectory();
                const auto start = root.absoluteFilePath(field->text());
                const QString filter = "JavaScript (*.js *.mjs *.cjs)";
                const auto file = output
                    ? QFileDialog::getSaveFileName(this, label, start, filter, nullptr, QFileDialog::DontConfirmOverwrite)
                    : QFileDialog::getOpenFileName(this, label, start, filter);
                if (!file.isEmpty())
                    field->setText(root.relativeFilePath(file));
            });
            return field;
        };
        jsEntry = fileRow("Входной файл", false);
        jsOutput = fileRow("Выходной файл", true);
        jsMode = new QComboBox;
        jsMode->addItems({"Папка входного файла", "Указанные пути", "Не отслеживать изменения"});
        auto *paths = member(js, "watch");
        if (json_object_is_type(paths, json_type_array))
            jsMode->setCurrentIndex(json_object_array_length(paths) ? 1 : 2);
        form->addRow("Отслеживать", jsMode);
        jsPaths = listField(form, "Отслеживаемые пути", listText(paths));
        jsPaths->setMaximumHeight(68);
        auto *flags = new QHBoxLayout;
        jsMinify = new QCheckBox("Минификация");
        jsMinify->setChecked(json_object_get_boolean(member(js, "minify")));
        jsMap = new QCheckBox("Карты исходников (source maps)");
        jsMap->setChecked(!member(js, "sourceMap") || json_object_get_boolean(member(js, "sourceMap")));
        flags->addWidget(jsMinify);
        flags->addWidget(jsMap);
        flags->addStretch();
        form->addRow("", flags);
        const auto updateFields = [this, form] {
            const bool enabled = jsEnabled->isChecked();
            for (int row = 1; row < form->rowCount(); ++row)
                form->setRowVisible(row, enabled);
            form->setRowVisible(jsPaths, enabled && jsMode->currentIndex() == 1);
        };
        connect(jsEnabled, &QCheckBox::toggled, this, updateFields);
        connect(jsMode, &QComboBox::currentIndexChanged, this, updateFields);
        updateFields();
    }

    void setTask(int row, const QString &title, json_object *options)
    {
        if (row == tasks->rowCount())
            tasks->insertRow(row);
        auto *item = new QTableWidgetItem(title);
        constexpr int format = JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE;
        item->setData(Qt::UserRole, QByteArray(json_object_to_json_string_ext(options, format)));
        tasks->setItem(row, 0, item);
        const QString command = QString::fromUtf8(json_object_to_json_string_ext(member(options, "command"), format));
        const QString paths = listText(member(options, "watch"));
        tasks->setItem(row, 1, new QTableWidgetItem(command));
        tasks->setItem(row, 2, new QTableWidgetItem(paths.isEmpty() ? "Вручную" : paths));
        for (int column = 0; column < 3; ++column)
            tasks->item(row, column)->setToolTip(tasks->item(row, column)->text());
        tasks->resizeRowToContents(row);
    }

    void editTask(int row)
    {
        const bool adding = row < 0;
        auto *item = adding ? nullptr : tasks->item(row, 0);
        auto options = parseConfig(adding ? QByteArray("{}") : item->data(Qt::UserRole).toByteArray());
        if (!json_object_is_type(options.get(), json_type_object))
            options.reset(json_object_new_object());
        QDialog editor(this);
        editor.setWindowTitle(adding ? "Добавить задачу" : "Изменить задачу");
        editor.resize(620, 310);
        auto *form = new QFormLayout(&editor);
        auto *title = new QLineEdit(adding ? QString() : item->text());
        title->setPlaceholderText("Проверка PHP");
        form->addRow("Имя задачи", title);
        auto *command = new QPlainTextEdit;
        command->setPlaceholderText(R"(["php", "-l", "www/index.php"])");
        if (!adding)
            command->setPlainText(tasks->item(row, 1)->text());
        form->addRow("Программа и аргументы", command);
        form->addRow(new QLabel("Укажи JSON-массив. Например, [\"php\", \"-l\", \"www/index.php\"]."));
        auto *paths = listField(form, "Отслеживаемые пути", listText(member(options.get(), "watch")));
        paths->setPlaceholderText("Один путь на строку. Оставь пустым для ручного запуска.");
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        buttons->button(QDialogButtonBox::Ok)->setText(adding ? "Добавить" : "Применить");
        buttons->button(QDialogButtonBox::Cancel)->setText("Отмена");
        form->addRow(buttons);
        connect(buttons, &QDialogButtonBox::rejected, &editor, &QDialog::reject);
        connect(buttons, &QDialogButtonBox::accepted, &editor, [&] {
            const QString key = title->text();
            if (key == "images" && imagesEnabled->isChecked()) {
                QMessageBox::warning(&editor, "Задача сборки", "Имя images занято обработкой изображений.");
                return;
            }
            if (key.trimmed().isEmpty() || (key == "javascript" && jsEnabled->isChecked())) {
                QMessageBox::warning(&editor, "Задача сборки", "Укажи имя задачи. Имя javascript занято при включённой сборке JS.");
                return;
            }
            for (int i = 0; i < tasks->rowCount(); ++i) {
                if (i != row && tasks->item(i, 0)->text() == key) {
                    QMessageBox::warning(&editor, "Задача сборки", "Задача с таким именем уже есть.");
                    return;
                }
            }
            auto args = parseConfig(command->toPlainText().toUtf8());
            bool valid = json_object_is_type(args.get(), json_type_array) &&
                         json_object_array_length(args.get()) &&
                         !stringValue(json_object_array_get_idx(args.get(), 0)).trimmed().isEmpty();
            for (size_t i = 0; valid && i < json_object_array_length(args.get()); ++i)
                valid = json_object_is_type(json_object_array_get_idx(args.get(), i), json_type_string);
            if (!valid) {
                QMessageBox::warning(&editor, "Задача сборки", "Введи массив строк с именем программы и аргументами.");
                return;
            }
            json_object_object_add(options.get(), "command", args.release());
            if (paths->toPlainText() != listText(member(options.get(), "watch"))) {
                Json watchList(jsonList(paths), json_object_put);
                if (json_object_array_length(watchList.get()))
                    json_object_object_add(options.get(), "watch", watchList.release());
                else
                    json_object_object_del(options.get(), "watch");
            }
            const int index = adding ? tasks->rowCount() : row;
            setTask(index, key, options.get());
            tasks->selectRow(index);
            editor.accept();
        });
        editor.exec();
    }

    void addTasks(QFormLayout *form, json_object *entries)
    {
        tasks = new QTableWidget(0, 3);
        tasks->setHorizontalHeaderLabels({"Имя задачи", "Программа и аргументы", "Отслеживаемые пути"});
        tasks->setSelectionBehavior(QAbstractItemView::SelectRows);
        tasks->setSelectionMode(QAbstractItemView::SingleSelection);
        tasks->setEditTriggers(QAbstractItemView::NoEditTriggers);
        tasks->verticalHeader()->hide();
        tasks->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
        tasks->setColumnWidth(0, 175);
        tasks->setColumnWidth(2, 210);
        tasks->setMinimumHeight(68);
        tasks->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        if (json_object_is_type(entries, json_type_object)) {
            json_object_object_foreach(entries, key, value) {
                setTask(tasks->rowCount(), QString::fromUtf8(key), value);
            }
        }
        form->addRow(tasks);
        tasks->setToolTip("Вывод команд доступен в журнале проекта.");
        auto *actions = new QHBoxLayout;
        auto *add = new QPushButton(breezeIcon("list-add"), "Добавить задачу");
        auto *edit = new QPushButton(breezeIcon("document-properties"), "Изменить");
        auto *remove = new QPushButton(breezeIcon("paint-none"), "Удалить задачу");
        actions->setSpacing(6);
        actions->addWidget(add);
        actions->addWidget(edit);
        actions->addWidget(remove);
        actions->addStretch();
        form->addRow(actions);
        const auto update = [this, edit, remove] {
            const bool selected = !tasks->selectedItems().isEmpty();
            edit->setEnabled(selected);
            remove->setEnabled(selected);
        };
        connect(tasks, &QTableWidget::itemSelectionChanged, this, update);
        connect(tasks, &QTableWidget::cellDoubleClicked, this, [this](int row, int) { editTask(row); });
        connect(add, &QPushButton::clicked, this, [this] { editTask(-1); });
        connect(edit, &QPushButton::clicked, this, [this] { editTask(tasks->currentRow()); });
        connect(remove, &QPushButton::clicked, this, [this] { tasks->removeRow(tasks->currentRow()); });
        update();
    }

    void addTarget(const QString &input, const QString &output)
    {
        const int row = targets->rowCount();
        targets->insertRow(row);
        targets->setItem(row, 0, new QTableWidgetItem(input));
        targets->setItem(row, 1, new QTableWidgetItem(output));
    }

    static QString suggestedCss(const QString &scss)
    {
        const QFileInfo input(QDir::fromNativeSeparators(scss));
        return QDir::cleanPath(input.dir().filePath(input.completeBaseName() + ".css"));
    }

    QString browseTarget(QWidget *parent, bool output, const QString &current) const
    {
        const QDir project = projectDirectory();
        const auto start = project.absoluteFilePath(QDir::fromNativeSeparators(current));
        QString chosen = output
            ? QFileDialog::getSaveFileName(parent, "Выбрать файл CSS", start, "CSS (*.css)", nullptr, QFileDialog::DontConfirmOverwrite)
            : QFileDialog::getOpenFileName(parent, "Выбрать исходный SCSS", start, "SCSS (*.scss)");
        if (chosen.isEmpty()) return {};
        if (output && QFileInfo(chosen).suffix().isEmpty())
            chosen += ".css";
        return project.relativeFilePath(chosen);
    }

    void addTargetDialog()
    {
        QDialog dialog(this);
        dialog.setWindowTitle("Добавить пару SCSS → CSS");
        auto *form = new QFormLayout(&dialog);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        auto field = [this, form, &dialog](const QString &label, bool output) {
            auto *row = new QHBoxLayout;
            auto *line = new QLineEdit;
            line->setAccessibleName(label);
            auto *browse = new QPushButton(breezeIcon("document-open"), "Обзор…");
            browse->setAccessibleName("Обзор " + label);
            row->addWidget(line, 1);
            row->addWidget(browse);
            form->addRow(label, row);
            connect(browse, &QPushButton::clicked, &dialog, [this, &dialog, line, output] {
                const auto chosen = browseTarget(&dialog, output, line->text());
                if (!chosen.isEmpty()) line->setText(chosen);
            });
            return line;
        };
        auto *input = field("Исходный SCSS", false);
        auto *output = field("Готовый CSS", true);
        input->setPlaceholderText("Путь к файлу .scss");
        output->setPlaceholderText("Путь к файлу .css");
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        auto *ok = buttons->button(QDialogButtonBox::Ok);
        ok->setText("Добавить");
        ok->setIcon(breezeIcon("list-add"));
        buttons->button(QDialogButtonBox::Cancel)->setText("Отмена");
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        form->addRow(buttons);
        const auto update = [input, output, ok] {
            ok->setEnabled(input->text().endsWith(".scss", Qt::CaseInsensitive) &&
                           output->text().endsWith(".css", Qt::CaseInsensitive));
        };
        connect(input, &QLineEdit::textChanged, &dialog, [input, output, suggested = QString(), update]() mutable {
            const QString next = input->text().endsWith(".scss", Qt::CaseInsensitive)
                ? suggestedCss(input->text()) : QString();
            if (output->text().isEmpty() || output->text() == suggested)
                output->setText(next);
            suggested = next;
            update();
        });
        connect(output, &QLineEdit::textChanged, &dialog, update);
        update();
        dialog.resize(650, dialog.sizeHint().height());
        if (dialog.exec() != QDialog::Accepted) return;
        addTarget(QDir::fromNativeSeparators(input->text()), QDir::fromNativeSeparators(output->text()));
        targets->setCurrentCell(targets->rowCount() - 1, 0);
    }

    void chooseTarget(bool output)
    {
        int row = targets->currentRow();
        const auto current = row >= 0 ? targets->item(row, output ? 1 : 0)->text() : QString();
        const auto relative = browseTarget(this, output, current);
        if (relative.isEmpty()) return;
        if (row < 0) {
            addTarget(relative, {});
            row = targets->rowCount() - 1;
        } else {
            targets->item(row, output ? 1 : 0)->setText(relative);
        }
        if (!output && targets->item(row, 1)->text().isEmpty())
            targets->item(row, 1)->setText(suggestedCss(relative));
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
        json_object_object_add(obj, "scssExclude", jsonList(scssExclude));
        json_object_object_add(obj, "style", jsonString(style->currentIndex() ? "compressed" : "expanded"));
        json_object_object_add(obj, "cssIndent", jsonString(indent->currentData().toString()));
        json_object_object_add(obj, "cssIndentWidth", json_object_new_int(indentWidth->value()));
        json_object_object_add(obj, "cssIndentTabs", json_object_new_int(indentTabs->value()));
        json_object_object_add(obj, "cssProcessor", jsonString(processor->currentData().toString()));
        json_object_object_add(obj, "sourceMap", json_object_new_boolean(sourceMap->isChecked()));
        json_object_object_add(obj, "logMaxRows", json_object_new_int(logRows->value()));
        json_object_object_add(obj, "logMaxMiB", json_object_new_int(logSize->value()));
        json_object_object_add(obj, "logArchives", json_object_new_int(logArchives->value()));
        json_object_object_add(obj, "phpErrorLog", jsonString(phpErrorLog->text()));
        json_object_object_add(obj, "notifications", json_object_new_boolean(notifications->isChecked()));
        json_object_object_add(obj, "scssNotifications", json_object_new_boolean(scssNotifications->isChecked()));
        json_object_object_add(obj, "errorNotifications", json_object_new_boolean(errorNotifications->isChecked()));
        json_object_object_add(obj, "tray", json_object_new_boolean(tray->isChecked()));
        json_object_object_add(obj, "silenceDeprecations", jsonList(warnings));

        {
            auto *images = json_object_new_object();
            json_object_object_add(images, "input", jsonString(QDir::fromNativeSeparators(imageInput->text().trimmed())));
            json_object_object_add(images, "output", jsonString(QDir::fromNativeSeparators(imageOutput->text().trimmed())));
            auto *rules = json_object_new_object();
            auto *cases = json_object_new_object();
            for (int row = 0; row < imageRules->rowCount(); ++row) {
                auto *item = imageRules->item(row, 1);
                if (auto rule = parseConfig(item->data(Qt::UserRole).toByteArray()))
                    json_object_object_add(cases, item->text().toUtf8().constData(), rule.release());
                const auto *allow = qobject_cast<QCheckBox *>(imageRules->cellWidget(row, 0));
                auto *mode = qobject_cast<QComboBox *>(imageRules->cellWidget(row, 2));
                json_object_object_add(rules, imageRules->item(row, 1)->text().toUtf8().constData(),
                                       jsonString(allow->isChecked() ? mode->currentData().toString() : "original"));
            }
            json_object_object_add(images, "convertFolders", rules);
            json_object_object_add(images, "caseFolders", cases);
            json_object_object_add(images, "quality", json_object_new_int(imageQuality->value()));
            json_object_object_add(images, "width", json_object_new_int(imageWidth->value()));
            json_object_object_add(images, "height", json_object_new_int(imageHeight->value()));
            auto *sizes = json_object_new_array();
            for (const auto &entry : thumbnails) {
                auto *size = json_object_new_object();
                json_object_object_add(size, "size", json_object_new_int(entry.first));
                json_object_object_add(size, "suffix", jsonString(entry.second));
                json_object_array_add(sizes, size);
            }
            json_object_object_add(images, "thumbnails", sizes);
            json_object_object_add(images, "optimizeSvg", json_object_new_boolean(optimizeSvg->isChecked()));
            json_object_object_add(images, "exclude", jsonList(imageExclude));
            json_object_object_add(images, "removeStale", json_object_new_boolean(removeStale->isChecked()));
            json_object_object_add(images, "removeRenamed", json_object_new_boolean(removeRenamed->isChecked()));
            json_object_object_add(images, "removeMissing", json_object_new_boolean(removeMissing->isChecked()));
            json_object_object_add(images, "watch", json_object_new_boolean(imageWatch->isChecked()));
            json_object_object_add(obj, imagesEnabled->isChecked() ? "images" : "disabledImages", images);
        }
        if (jsEnabled->isChecked()) {
            auto *js = json_object_new_object();
            json_object_object_add(js, "entry", jsonString(jsEntry->text()));
            json_object_object_add(js, "output", jsonString(jsOutput->text()));
            json_object_object_add(js, "minify", json_object_new_boolean(jsMinify->isChecked()));
            json_object_object_add(js, "sourceMap", json_object_new_boolean(jsMap->isChecked()));
            if (jsMode->currentIndex() != 0)
                json_object_object_add(js, "watch", jsMode->currentIndex() == 1 ? jsonList(jsPaths) : json_object_new_array());
            json_object_object_add(obj, "javascript", js);
        } else {
            json_object_object_add(obj, "javascript", json_object_new_boolean(false));
        }
        auto *entries = json_object_new_object();
        for (int row = 0; row < tasks->rowCount(); ++row) {
            auto *item = tasks->item(row, 0);
            auto options = parseConfig(item->data(Qt::UserRole).toByteArray());
            json_object_object_add(entries, item->text().toUtf8().constData(), options.release());
        }
        json_object_object_add(obj, "tasks", entries);

        auto *files = json_object_new_object();
        for (int row = 0; row < targets->rowCount(); ++row) {
            const QByteArray input = targets->item(row, 0)->text().toUtf8();
            json_object_object_add(files, input.constData(), jsonString(targets->item(row, 1)->text()));
        }
        json_object_object_add(obj, "targets", files);

        auto *reload = live->isChecked() ? json_object_new_object() : json_object_new_boolean(false);
        if (live->isChecked()) {
            if (serverMode->currentIndex())
                json_object_object_add(reload, "staticRoot", jsonString(siteRoot->text()));
            else
                json_object_object_add(reload, "proxy", jsonString(proxy->text()));
            for (int row = 0; row < routes->rowCount(); row++) {
                const char *kind = routeIsProxy(row) ? "proxyRoutes" : "staticRoutes";
                auto *map = member(reload, kind);
                if (!map) {
                    map = json_object_new_object();
                    json_object_object_add(reload, kind, map);
                }
                const auto key = routes->item(row, RoutePath)->text().trimmed().toUtf8();
                json_object_object_add(map, key.constData(), jsonString(routes->item(row, RouteTarget)->text().trimmed()));
            }
            json_object_object_add(reload, "cssMode", jsonString(cssMode->currentData().toString()));
            json_object_object_add(reload, "port", json_object_new_int(port->value()));
            json_object_object_add(reload, "lan", json_object_new_boolean(lan->isChecked()));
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

    void importSettings()
    {
        const auto source = QFileDialog::getOpenFileName(this, "Импорт настроек",
            QFileInfo(path).dir().absolutePath(), "JSON (*.json)");
        if (!source.isEmpty()) importFromFile(source);
    }

public:
    // Also usable by the project-dialog regression test without a native file chooser.
    void importFromFile(const QString &source)
    {
        QString error;
        auto importedConfig = parseConfig(readSettingsFile(source, error));
        if (!error.isEmpty() || !makePortable(importedConfig.get(), QFileInfo(source).dir(), error)) {
            showError(error.isEmpty() ? "Не удалось прочитать настройки JSON." : error);
            return;
        }
        QMessageBox confirm(QMessageBox::Question, "Импорт настроек",
            "Заменить текущие настройки в редакторе? Несохранённые изменения будут потеряны. "
            "Имя и основная папка проекта сохранятся. Настройки запишутся только после сохранения.",
            QMessageBox::Ok | QMessageBox::Cancel, this);
        confirm.setDefaultButton(QMessageBox::Cancel);
        if (member(importedConfig.get(), "tasks"))
            confirm.setCheckBox(new QCheckBox("Импортировать пользовательские команды (только из доверенного файла)"));
        if (confirm.exec() != QMessageBox::Ok) return;
        const bool importCommands = confirm.checkBox() && confirm.checkBox()->isChecked();
        const QString projectName = name->text();
        const QString root = projectRoot->text();
        prepareSample(importedConfig.get(), projectName, importCommands);
        json_object_object_add(importedConfig.get(), "projectRoot", jsonString(root.isEmpty() ? "." : root));
        const QByteArray bytes(json_object_to_json_string_ext(importedConfig.get(), JSON_C_TO_STRING_PRETTY));
        // Rebuild all pages from the same JSON, including unrecognised options.
        // Defer deleting the button that emitted clicked() until the slot returns.
        QTimer::singleShot(0, this, [this, bytes] {
            auto importedConfig = parseConfig(bytes);
            if (!importedConfig) return;
            editSource = bytes;
            imported = true;
            delete formBody;
            buildForm(importedConfig.get());
        });
    }

private:
    void save(bool restart = false, bool exporting = false)
    {
        const int result = restart ? SWATCH_SETTINGS_APPLY : QDialog::Accepted;
        if (jsEnabled->isChecked() && jsMode->currentIndex() == 1 && jsPaths->toPlainText().trimmed().isEmpty()) {
            showError("Укажи пути наблюдения JavaScript или выбери другой режим.");
            return;
        }
        const Json edited = values();
        if (live->isChecked()) {
            QSet<QString> seen;
            for (int row = 0; row < routes->rowCount(); ++row) {
                const QString path = routes->item(row, RoutePath)->text().trimmed();
                if (path.isEmpty() || path == "/" || seen.contains(path)) {
                    showError("Укажи уникальный путь раздела, например /cluebook/.");
                    return;
                }
                seen.insert(path);
                if (routes->item(row, RouteTarget)->text().trimmed().isEmpty()) {
                    showError(routeIsProxy(row) ? "Укажи адрес прокси для " + path : "Выбери папку для " + path);
                    return;
                }
            }
        }
        if (size_t(targets->rowCount()) != size_t(json_object_object_length(member(edited.get(), "targets")))) {
            showError("Каждый исходный SCSS-файл должен быть указан только один раз.");
            return;
        }
        const bool changed = imported || !json_object_equal(edited.get(), baseline.get());
        if (!exporting && !creating && !changed && !restart) {
            accept();
            return;
        }

        const Json config = parseConfig(editSource);
        // Freeze the inherited SCSS choice when changing the old shared flag.
        if (!member(config.get(), "scssNotifications") &&
            !json_object_equal(member(edited.get(), "notifications"), member(baseline.get(), "notifications")))
            json_object_object_add(config.get(), "scssNotifications", json_object_new_boolean(scssNotifications->isChecked()));
        json_object_object_foreach(edited.get(), key, value) {
            auto *before = member(baseline.get(), key);
            if (json_object_equal(value, before))
                continue;
            const bool imageSection = qstrcmp(key, "images") == 0 || qstrcmp(key, "disabledImages") == 0;
            if (imageSection) {
                // Move the original object so a toggle preserves even unrecognised options.
                const char *other = imagesEnabled->isChecked() ? "disabledImages" : "images";
                if (!before && member(config.get(), other)) {
                    before = member(baseline.get(), other);
                    json_object_object_add(config.get(), key, json_object_get(member(config.get(), other)));
                }
                json_object_object_del(config.get(), other);
                if (json_object_equal(value, before)) continue;
            }
            auto *previous = member(config.get(), key);
            if (qstrcmp(key, "watch") == 0 && watch->text().isEmpty() && !targets->rowCount() && (jsEnabled->isChecked() || imagesEnabled->isChecked())) {
                json_object_object_del(config.get(), key);
                continue;
            }
            if (qstrcmp(key, "javascript") == 0 && !jsEnabled->isChecked()) {
                json_object_object_del(config.get(), key);
                continue;
            }
            if ((imageSection || qstrcmp(key, "javascript") == 0 || qstrcmp(key, "liveReload") == 0 ||
                 qstrcmp(key, "lightningCss") == 0 || qstrcmp(key, "autoprefixer") == 0)
                && json_object_is_type(value, json_type_object)
                && json_object_is_type(previous, json_type_object)) {
                json_object_object_foreach(value, option, setting) {
                    if (!json_object_equal(setting, member(before, option)))
                        json_object_object_add(previous, option, json_object_get(setting));
                }
                if (imageSection) {
                    json_object_object_del(previous, "format");
                    if (member(previous, "thumbnails")) json_object_object_del(previous, "thumbnail");
                }
                if (qstrcmp(key, "liveReload") == 0) {
                    json_object_object_del(previous, member(value, "staticRoot") ? "proxy" : "staticRoot");
                    for (const char *kind : {"staticRoutes", "proxyRoutes"})
                        if (!member(value, kind)) json_object_object_del(previous, kind);
                }
                if (qstrcmp(key, "javascript") == 0 && !member(value, "watch"))
                    json_object_object_del(previous, "watch");
                if (qstrcmp(key, "lightningCss") == 0 && !member(value, "browsers"))
                    json_object_object_del(previous, "browsers");
            } else if (qstrcmp(key, "name") == 0 && name->text().isEmpty()) {
                json_object_object_del(config.get(), key);
            } else {
                json_object_object_add(config.get(), key, json_object_get(value));
            }
        }
        if (exporting) {
            QString error;
            if (!makePortable(config.get(), QFileInfo(path).dir(), error)) {
                showError(error);
                return;
            }
            const auto destination = QFileDialog::getSaveFileName(this, "Экспорт настроек",
                QFileInfo(path).dir().filePath("swatch-template.json"), "JSON (*.json)");
            if (destination.isEmpty()) return;
            const QByteArray data(json_object_to_json_string_ext(config.get(), JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE));
            if (!writeTemplate(destination, path, data + '\n', error))
                showError(error);
            return;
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
    QByteArray editSource;
    bool imported = false;
    QWidget *formBody = nullptr;
    QPlainTextEdit *scssExclude;
    QTableWidget *routes;
    QComboBox *serverMode, *cssMode;
    QLineEdit *siteRoot;
    QLineEdit *name, *projectRoot, *description, *watch, *proxy, *liveWatch, *phpErrorLog;
    QLineEdit *jsEntry, *jsOutput;
    QCheckBox *imagesEnabled, *imageWatch, *removeStale, *removeRenamed, *removeMissing;
    QLineEdit *imageInput, *imageOutput;
    QTableWidget *imageRules;
    QSpinBox *imageQuality, *imageWidth, *imageHeight;
    QPushButton *imageThumb;
    QCheckBox *optimizeSvg;
    QList<QPair<int, QString>> thumbnails;
    QPlainTextEdit *imageExclude;
    QCheckBox *jsEnabled, *jsMinify, *jsMap;
    QComboBox *jsMode;
    QPlainTextEdit *jsPaths;
    QTableWidget *targets, *tasks;
    QComboBox *style, *indent, *processor, *flexbox, *grid;
    QCheckBox *sourceMap, *live, *lan, *notifications, *scssNotifications, *errorNotifications, *tray, *removePrefixes;
    QSpinBox *logRows, *logSize, *logArchives;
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

bool editNewConfig(const QString &path, const QString &name, Json sample, const QString &replaceDigest)
{
    QFile file(QCoreApplication::applicationDirPath() + "/swatch.default.json");
    const bool useSample = bool(sample);
    auto config = std::move(sample);
    if (!useSample && file.open(QIODevice::ReadOnly))
        config = parseConfig(file.readAll());
    if (!json_object_is_type(config.get(), json_type_object)) {
        QMessageBox::warning(nullptr, "Новый проект Swatch", "Не удалось прочитать шаблон настроек Swatch.");
        return false;
    }
    auto *obj = config.get();
    json_object_object_add(obj, "name", jsonString(name));
    const QDir root = QFileInfo(path).dir();
    if (!useSample && !QFileInfo(root.filePath("www/assets/scss/main.scss")).isFile()) {
        const bool scss = QFileInfo(root.filePath("scss")).isDir();
        json_object_object_add(obj, "watch", jsonString(scss ? "scss" : "."));
        auto *targets = json_object_new_object();
        json_object_object_add(targets, scss ? "scss/main.scss" : "main.scss", jsonString("css/main.css"));
        json_object_object_add(obj, "targets", targets);
    }
    const QByteArray defaults(json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN));
    SettingsDialog dialog(path, name, defaults, obj, true, replaceDigest);
    return dialog.exec() == QDialog::Accepted;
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
    auto *browse = new QPushButton(breezeIcon("folder-open"), "Обзор…");
    auto *location = new QHBoxLayout;
    location->addWidget(folder, 1);
    location->addWidget(browse);
    form->addRow("Каталог проекта", location);
    QObject::connect(browse, &QPushButton::clicked, &wizard, [folder, &wizard] {
        const QString chosen = QFileDialog::getExistingDirectory(&wizard, "Каталог проекта", folder->text());
        if (!chosen.isEmpty())
            folder->setText(chosen);
    });
    auto *source = new QComboBox;
    source->addItems({"Стандартные настройки", "По образцу проекта", "Импорт из файла JSON"});
    form->addRow("Настройки", source);
    auto *samples = new QComboBox;
    const auto projects = projectSamples();
    for (auto it = projects.cbegin(); it != projects.cend(); ++it) {
        samples->addItem(it.key(), it.value());
        samples->setItemData(samples->count() - 1, it.value(), Qt::ToolTipRole);
    }
    if (projects.isEmpty()) samples->setPlaceholderText("Нет зарегистрированных проектов");
    form->addRow("Образец", samples);
    auto *fileName = new QLineEdit;
    auto *choose = new QPushButton(breezeIcon("document-open"), "Обзор…");
    auto *fileRow = new QHBoxLayout;
    fileRow->addWidget(fileName, 1);
    fileRow->addWidget(choose);
    form->addRow("Файл JSON", fileRow);
    QObject::connect(choose, &QPushButton::clicked, &wizard, [&] {
        const auto selected = QFileDialog::getOpenFileName(&wizard, "Импорт настроек", fileName->text(), "JSON (*.json)");
        if (!selected.isEmpty()) fileName->setText(selected);
    });
    auto *commands = new QCheckBox("Перенести пользовательские задачи сборки");
    commands->setToolTip("Команды могут запускать программы. Переноси их только из доверенного источника.");
    form->addRow("", commands);
    auto *note = new QLabel("Скопируются только настройки. Сетевой доступ и удаление изображений будут выключены.");
    note->setWordWrap(true);
    form->addRow("", note);
    auto updateSource = [&] {
        const int mode = source->currentIndex();
        form->setRowVisible(samples, mode == 1);
        form->setRowVisible(fileRow, mode == 2);
        form->setRowVisible(commands, mode != 0);
        form->setRowVisible(note, mode != 0);
        commands->setChecked(false);
        wizard.resize(wizard.width(), wizard.sizeHint().height());
    };
    QObject::connect(source, &QComboBox::currentIndexChanged, &wizard, updateSource);
    QObject::connect(samples, &QComboBox::currentIndexChanged, commands, [commands] { commands->setChecked(false); });
    QObject::connect(fileName, &QLineEdit::textChanged, commands, [commands] { commands->setChecked(false); });
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText("Далее");
    buttons->button(QDialogButtonBox::Ok)->setIcon(breezeIcon("go-next"));
    buttons->button(QDialogButtonBox::Cancel)->setText("Отмена");
    buttons->button(QDialogButtonBox::Cancel)->setIcon(breezeIcon("dialog-cancel"));
    form->addRow(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &wizard, &QDialog::reject);
    updateSource();
    Json sample(nullptr, json_object_put);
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
        if (source->currentIndex()) {
            if (QFileInfo::exists(path) || QFileInfo(path).isSymLink()) {
                QMessageBox::warning(&wizard, wizard.windowTitle(), "Выбери другую папку. В этой уже есть swatch.json.");
                return;
            }
            const auto from = source->currentIndex() == 1 ? samples->currentData().toString() : fileName->text().trimmed();
            if (!QFileInfo(from).isFile()) {
                QMessageBox::warning(&wizard, wizard.windowTitle(), "Файл настроек не найден.\n" + from);
                return;
            }
            QString error;
            auto bytes = readSettingsFile(from, error);
            if (bytes.startsWith("\xef\xbb\xbf")) bytes.remove(0, 3);
            auto candidate = parseConfig(bytes);
            if (!error.isEmpty() || !json_object_is_type(candidate.get(), json_type_object)) {
                QMessageBox::warning(&wizard, wizard.windowTitle(), error.isEmpty() ? "Проверь формат файла JSON." : error);
                return;
            }
            prepareSample(candidate.get(), name, commands->isChecked());
            if (!makePortable(candidate.get(), QFileInfo(from).dir(), error)) {
                QMessageBox::warning(&wizard, wizard.windowTitle(), error);
                return;
            }
            const QDir destination = QFileInfo(path).dir();
            adaptSample(candidate.get(), destination);
            auto *live = member(candidate.get(), "liveReload");
            if (auto *root = member(live, "staticRoot")) {
                const QString site = stringValue(root);
                if (site.isEmpty() || !QFileInfo(destination, site).isDir()) {
                    const QString chosen = QFileDialog::getExistingDirectory(&wizard,
                        "Папка сайта из образца не найдена. Выбери папку сайта", destination.absolutePath());
                    if (chosen.isEmpty()) return;
                    json_object_object_add(live, "staticRoot", jsonString(destination.relativeFilePath(chosen)));
                }
            }
            if (sampleNeedsSetup(candidate.get()))
                QMessageBox::information(&wizard, "Новый проект Swatch",
                    "В новом проекте не осталось настроек сборки или разделов сайта из образца. "
                    "В следующем окне добавь пару SCSS → CSS, включи JavaScript, обработку изображений "
                    "или настрой встроенный HTTP-сервер.");
            sample = std::move(candidate);
            wizard.accept();
            return;
        }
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

    if (editNewConfig(path, name, std::move(sample), replaceDigest))
        QMessageBox::information(nullptr, wizard.windowTitle(), "Проект создан и добавлен в список Swatch.");
}

#ifdef Q_OS_LINUX
void projectsWindow()
{
    QDialog dialog;
    dialog.setWindowTitle("Swatch");
    dialog.setWindowIcon(QIcon(QCoreApplication::applicationDirPath() + "/icons/icon.svg"));
    dialog.resize(760, 320);
    auto *layout = new QVBoxLayout(&dialog);
    layout->addWidget(new QLabel("Проекты Swatch"));
    auto *projects = new QTreeWidget;
    layout->addWidget(projects, 1);
    bool showEmpty = true;
    auto registered = projectSamples(&showEmpty);
    populateProjectPicker(projects, registered, !showEmpty);
    auto offerConfig = [&](QTreeWidgetItem *item) {
        const QString path = item->data(0, ProjectConfigRole).toString();
        const QFileInfo config(path);
        if (config.isFile()) return false;
        if (!config.dir().exists()) {
            QMessageBox::warning(&dialog, "Swatch", "Папка проекта недоступна.\n" + config.absolutePath());
            return true;
        }
        QMessageBox prompt(QMessageBox::Question, "Swatch", "Создать конфиг проекта?\n" + path,
                           QMessageBox::Yes | QMessageBox::No, &dialog);
        prompt.setTextFormat(Qt::PlainText);
        prompt.button(QMessageBox::Yes)->setText("Создать…");
        prompt.button(QMessageBox::No)->setText("Отмена");
        if (prompt.exec() == QMessageBox::Yes) {
            const QString alias = item->data(0, ProjectAliasRole).toString();
            if (editNewConfig(path, alias, Json(nullptr, json_object_put), {})) {
                populateProjectPicker(projects, registered, !showEmpty);
                for (int i = 0; i < projects->topLevelItemCount(); ++i) {
                    auto *row = projects->topLevelItem(i);
                    if (row->data(0, ProjectAliasRole).toString() == alias)
                        projects->setCurrentItem(row);
                }
            }
        }
        return true;
    };
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    buttons->button(QDialogButtonBox::Close)->setText("Закрыть");
    auto *start = buttons->addButton("Запустить", QDialogButtonBox::ActionRole);
    start->setIcon(breezeIcon("media-playback-playing"));
    auto *settings = buttons->addButton("Настройки…", QDialogButtonBox::ActionRole);
    settings->setIcon(breezeIcon("configure"));
    auto *create = buttons->addButton("Новый проект…", QDialogButtonBox::ActionRole);
    create->setIcon(breezeIcon("folder-new"));
    auto *remove = buttons->addButton("Удалить проект", QDialogButtonBox::ActionRole);
    remove->setIcon(breezeIcon("edit-delete"));
    auto *empty = new QLabel;
    layout->insertWidget(1, empty);
    auto updateEmpty = [&] {
        empty->setText(registered.isEmpty() ? "Нет зарегистрированных проектов. Создай новый проект." : "Все проекты без swatch.json скрыты.");
        empty->setVisible(!projects->topLevelItemCount());
    };
    layout->addWidget(buttons);
    auto update = [=] {
        remove->setEnabled(projects->currentItem() != nullptr);
        start->setEnabled(projects->currentItem() != nullptr);
        settings->setEnabled(projects->currentItem() != nullptr);
    };
    QObject::connect(projects, &QTreeWidget::currentItemChanged, &dialog, update);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(remove, &QPushButton::clicked, &dialog, [&] {
        auto *item = projects->currentItem();
        if (!item) return;
        const QString alias = item->data(0, ProjectAliasRole).toString();
        const QString path = item->data(0, ProjectConfigRole).toString();
        QMessageBox prompt(QMessageBox::Question, "Удалить проект",
            "Удалить «" + alias + "» из списка?\n" + QFileInfo(path).absolutePath()
            + "\n\nПапка проекта и все файлы останутся на диске.", QMessageBox::Cancel, &dialog);
        prompt.setTextFormat(Qt::PlainText);
        prompt.button(QMessageBox::Cancel)->setText("Отмена");
        auto *confirm = prompt.addButton("Удалить", QMessageBox::DestructiveRole);
        prompt.setDefaultButton(QMessageBox::Cancel);
        prompt.exec();
        if (prompt.clickedButton() != confirm) return;
        const QString error = removeProjectEntry(alias, path);
        if (!error.isEmpty()) {
            QMessageBox::warning(&dialog, "Не удалось удалить проект", error);
            return;
        }
        registered = projectSamples(&showEmpty);
        populateProjectPicker(projects, registered, !showEmpty);
        updateEmpty();
        update();
    });
    QObject::connect(create, &QPushButton::clicked, &dialog, [&] {
        dialog.hide();
        newProject();
        dialog.accept();
    });
    QObject::connect(settings, &QPushButton::clicked, &dialog, [&] {
        auto *item = projects->currentItem();
        if (!item || offerConfig(item)) return;
        if (QProcess::startDetached(applicationFile("swatch-settings"),
                                    {item->data(0, ProjectConfigRole).toString(), item->data(0, ProjectAliasRole).toString()}))
            dialog.accept();
        else
            QMessageBox::warning(&dialog, "Swatch", "Не удалось открыть настройки.");
    });
    QObject::connect(start, &QPushButton::clicked, &dialog, [&] {
        auto *item = projects->currentItem();
        if (!item || offerConfig(item)) return;
        QProcess process;
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("SWATCH_SERVICE_PROJECT", item->data(0, ProjectAliasRole).toString());
        process.setProcessEnvironment(environment);
        process.start(applicationFile("swatch"), {"--start", "--config", item->data(0, ProjectConfigRole).toString()});
        if (process.waitForFinished(30000) && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0) {
            dialog.accept();
            return;
        }
        if (process.state() != QProcess::NotRunning) {
            process.kill();
            process.waitForFinished();
        }
        const auto error = QString::fromUtf8(process.readAllStandardError()).trimmed();
        QMessageBox warning(QMessageBox::Warning, "Swatch",
                            error.isEmpty() ? "Не удалось запустить проект." : error,
                            QMessageBox::Ok, &dialog);
        warning.setTextFormat(Qt::PlainText);
        warning.exec();
    });
    QObject::connect(projects, &QTreeWidget::itemDoubleClicked, start, &QPushButton::click);
    updateEmpty();
    update();
    dialog.exec();
}
#endif

} // namespace

#ifdef Q_OS_LINUX
static int trayMenu(const QStringList &args)
{
    swatch::TrayMenu menu;
    menu.setProject(args[4], args[5]);
    // Return row index + 10, reserving low exit codes for cancellation and errors.
    for (int i = 6; i + 2 < args.size(); i += 3) {
        if (args[i].isEmpty()) {
            menu.addSeparator();
            continue;
        }
        auto *action = menu.addAction(swatch::breezeIcon(args[i+1]), args[i]);
        action->setEnabled(args[i+2] == "1");
        action->setIconVisibleInMenu(true);
        action->setData(10 + (i - 6) / 3);
    }
    // Plasma supplies the click position. XWayland may report a stale cursor
    // on a different output while the panel still owns the pointer.
    QPoint pos(args[2].toInt(), args[3].toInt());
    QScreen *screen = QGuiApplication::screenAt(pos);
    if (!screen || pos.isNull() || pos == QPoint(-1, -1)) {
        pos = QCursor::pos();
        screen = QGuiApplication::screenAt(pos);
    }
    if (screen) {
        menu.setScreen(screen);
        const QRect area = screen->availableGeometry();
        const QSize size = menu.sizeHint();
        if (pos.y() + size.height() > area.bottom() + 1)
            pos.ry() -= size.height();
        pos.setX(qBound(area.left(), pos.x(), qMax(area.left(), area.right() + 1 - size.width())));
        pos.setY(qBound(area.top(), pos.y(), qMax(area.top(), area.bottom() + 1 - size.height())));
    }
    auto *selected = menu.exec(pos);
    return selected ? selected->data().toInt() : 0;
}
#endif

int main(int argc, char **argv)
{
    if (argc == 2 && QByteArray(argv[1]) == "--fetch-release")
        return swatch::fetchRelease();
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
    app.setApplicationName("Swatch");
#ifdef Q_OS_LINUX
    if (arguments.size() >= 9 && arguments[1] == "--tray-menu")
        return trayMenu(arguments);
    if (arguments.size() == 3 && arguments[1] == "--pick-project") {
        const auto choice = pickTrayProject(arguments[2]).toUtf8();
        return fwrite(choice.constData(), 1, choice.size(), stdout) == size_t(choice.size()) ? 0 : 1;
    }
#endif
#ifdef Q_OS_LINUX
    const XfceTheme theme;
#endif
    app.setWindowIcon(QIcon(QCoreApplication::applicationDirPath() + "/icons/swatch-settings" + iconExtension()));
    if (arguments.size() == 2 && arguments[1] == "--auto-update-check") {
        if (!scheduleUpdate(updatePreference(), true, true))
            return 0;
        UpdateDialog dialog;
        QTimer::singleShot(0, &dialog, [&dialog] { dialog.checkNow(true); });
        return app.exec();
    }
    if (arguments.size() == 2 && arguments[1] == "--about") {
        showAbout();
        return 0;
    }
    if (arguments.size() == 2 && arguments[1] == "--help") {
        showSettingsHelp(nullptr, {});
        return 0;
    }
#ifdef Q_OS_LINUX
    if (arguments.size() == 2 && arguments[1] == "--projects") {
        app.setDesktopFileName("swatch-site");
        projectsWindow();
        return 0;
    }
#endif
    const bool creating = arguments.size() == 2 && arguments[1] == "--new-project";
    const bool fromTray = arguments.size() == 4 && arguments[3] == "--from-tray";
    if (!creating && arguments.size() != 3 && !fromTray)
        return 1;
    const QString path = creating ? QString() : QFileInfo(arguments[1]).canonicalFilePath();
    const QString fallback = creating ? QString() : arguments[2];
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
