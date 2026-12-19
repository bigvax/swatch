#pragma once

#include <cmath>
#include <QLabel>
#include <QMenu>
#include <QPainter>
#include <QWidgetAction>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#else
#include <QSettings>
#include <QStandardPaths>
#endif

namespace swatch {

class TrayMenu final : public QMenu
{
    QColor background;
    QLabel *title = new QLabel;

public:
    TrayMenu()
    {
        auto *header = new QWidgetAction(this);

        title->setContentsMargins(10, 6, 10, 6);
        title->setTextFormat(Qt::RichText);
        header->setDefaultWidget(title);
        header->setEnabled(false);
        addAction(header);
    }

    void setProject(const QString &name, const QString &description)
    {
        QString text = "<b>" + name.toHtmlEscaped() + "</b>";
        if (!description.isEmpty())
            text += (" — " + description).toHtmlEscaped();

        // Keep short headers on one line and wrap the rest at the old
        // 360 px text limit (plus the label's horizontal margins).
        title->setMinimumSize(0, 0);
        title->setWordWrap(false);
        title->setText(text);
        const int width = qMin(title->sizeHint().width(), 380);
        title->setMaximumWidth(380);
        title->setWordWrap(true);
        // QMenu lays out QWidgetAction items using their size hints rather
        // than height-for-width. Reserve the full wrapped height explicitly.
        title->setMinimumSize(width, title->heightForWidth(width));
        // Notify QMenu that the existing action's geometry may have changed.
        actions().first()->setText(name + (description.isEmpty() ? QString() : " — " + description));
    }

private:
    // A signed contrast check rejects dark-on-light pairs even at high contrast.
    static bool readable(const QColor &base, const QColor &ink)
    {
        if (!base.isValid() || !ink.isValid() || base.alpha() != 255 || ink.alpha() != 255)
            return false;
        const auto luminance = [](const QColor &color) {
            const auto linear = [](double v) {
                return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
            };
            return 0.2126 * linear(color.redF()) + 0.7152 * linear(color.greenF()) +
                   0.0722 * linear(color.blueF());
        };
        return (luminance(ink) + 0.05) >= 4.5 * (luminance(base) + 0.05);
    }

protected:
    void showEvent(QShowEvent *event) override
    {
        QMenu::showEvent(event);
        // Keep the non-interactive header readable even in the disabled color group.
        const auto selection = palette().brush(QPalette::Active, QPalette::Highlight);
        background = selection.color();
        QColor text = palette().color(QPalette::Active, QPalette::HighlightedText);
        const bool useCaption = selection.style() == Qt::NoBrush || !readable(background, text) ||
                                background == palette().color(QPalette::Active, QPalette::Window);
        if (useCaption)
            background = QColor();
#ifdef Q_OS_WIN
        if (useCaption) {
            const auto systemColor = [](int role) {
                const auto rgb = GetSysColor(role);
                return QColor(GetRValue(rgb), GetGValue(rgb), GetBValue(rgb));
            };
            background = systemColor(COLOR_ACTIVECAPTION);
            text = systemColor(COLOR_CAPTIONTEXT);
        }
#else
        bool breezeBlue = false;
        if (qEnvironmentVariableIsSet("KDE_FULL_SESSION") ||
            qEnvironmentVariable("XDG_CURRENT_DESKTOP").split(':').contains("KDE", Qt::CaseInsensitive)) {
            // Preserve Breeze's standard blue selection with a white title.
            const QColor breeze("#3daee9");
            breezeBlue = selection.color() == breeze && selection.style() != Qt::NoBrush;
            const auto path = QStandardPaths::locate(QStandardPaths::GenericConfigLocation, "kdeglobals");
            if (!path.isEmpty()) {
                QSettings kde(path, QSettings::IniFormat);
                auto color = [&](const QString &key) {
                    const auto channels = kde.value(key).toStringList();
                    if (channels.size() < 3) return QColor();
                    int rgb[3];
                    for (int i = 0; i < 3; ++i) {
                        bool ok;
                        rgb[i] = channels[i].toInt(&ok);
                        if (!ok || rgb[i] < 0 || rgb[i] > 255) return QColor();
                    }
                    return QColor(rgb[0], rgb[1], rgb[2]);
                };
                const auto highlight = color("Colors:Selection/BackgroundNormal");
                breezeBlue = highlight == breeze;
                if (!breezeBlue && (useCaption || !highlight.isValid())) {
                    background = color("WM/activeBackground");
                    text = color("WM/activeForeground");
                }
            }
        }
        if (breezeBlue) {
            background = QColor("#3daee9");
            text = Qt::white;
        } else
#endif
        if (!readable(background, text)) {
            background = QColor("#475057");
            text = QColor("#ffffff");
        }
        title->setStyleSheet(QStringLiteral("background: transparent; color: %1; font-weight: normal;").arg(text.name()));
    }

    void paintEvent(QPaintEvent *event) override
    {
        QMenu::paintEvent(event);
        // Include the style's frame and padding around the header widget.
        const QRect header = actionGeometry(actions().first());
        QPainter(this).fillRect(0, 0, width(), header.bottom() + 1, background);
    }
};

} // namespace swatch
