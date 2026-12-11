#ifndef SWATCH_BREEZE_ICONS_H
#define SWATCH_BREEZE_ICONS_H

#include "breeze_svg.h"

#include <QApplication>
#include <QFile>
#include <QIcon>
#include <QIconEngine>
#include <QPainter>
#include <QPalette>
#include <QPixmapCache>
#include <QSvgRenderer>

#include <memory>

namespace swatch {

inline QPixmap breezePixmap(const QByteArray &svg, const QSize &size, const QPalette &palette,
                            QIcon::Mode mode = QIcon::Normal)
{
    const auto group = mode == QIcon::Disabled ? QPalette::Disabled : QPalette::Active;
    auto colors = breeze_default_palette(false);
    const bool selected = mode == QIcon::Selected;
    const struct { breeze_color role; QPalette::ColorRole qtRole; } roles[] = {
        {BREEZE_TEXT, selected ? QPalette::HighlightedText : QPalette::WindowText},
        {BREEZE_BACKGROUND, selected ? QPalette::Highlight : QPalette::Window},
        {BREEZE_HIGHLIGHT, QPalette::Highlight},
        {BREEZE_HIGHLIGHTED_TEXT, QPalette::HighlightedText},
        {BREEZE_ACCENT, QPalette::Accent},
    };
    for (const auto &role : roles) {
        const auto color = palette.color(group, role.qtRole).name().toLatin1();
        memcpy(colors.colors[role.role], color.constData(), sizeof colors.colors[role.role]);
    }
    if (mode == QIcon::Disabled) {
        for (const auto role : {BREEZE_ACCENT, BREEZE_POSITIVE, BREEZE_NEUTRAL, BREEZE_NEGATIVE})
            memcpy(colors.colors[role], colors.colors[BREEZE_TEXT], sizeof colors.colors[role]);
    }
    const std::unique_ptr<char, decltype(&free)> themed(breeze_recolor(svg.constData(), &colors), free);
    QSvgRenderer renderer(themed ? QByteArray(themed.get()) : svg);
    if (!renderer.isValid() || size.isEmpty())
        return {};
    QPixmap result(size);
    result.fill(Qt::transparent);
    QPainter painter(&result);
    renderer.setAspectRatioMode(Qt::KeepAspectRatio);
    renderer.render(&painter, QRectF(QPointF(), QSizeF(size)));
    painter.end();
    return result;
}

class BreezeIconEngine final : public QIconEngine
{
public:
    explicit BreezeIconEngine(const QString &name) : name(name)
    {
        const QString directory = QCoreApplication::applicationDirPath() + "/icons/breeze/";
        QFile compactFile(directory + "16/" + name + ".svg");
        QFile regularFile(directory + "22/" + name + ".svg");
        if (compactFile.open(QIODevice::ReadOnly))
            compact = compactFile.readAll();
        if (regularFile.open(QIODevice::ReadOnly))
            regular = regularFile.readAll();
    }

    QIconEngine *clone() const override { return new BreezeIconEngine(*this); }
    bool isNull() override { return compact.isEmpty() && regular.isEmpty(); }

    void paint(QPainter *painter, const QRect &rect, QIcon::Mode mode, QIcon::State state) override
    {
        const qreal scale = painter->device()->devicePixelRatioF();
        painter->drawPixmap(rect, scaledPixmap(rect.size() * scale, mode, state, scale));
    }

    QPixmap pixmap(const QSize &size, QIcon::Mode mode, QIcon::State state) override
    {
        return scaledPixmap(size, mode, state, 1);
    }

    QPixmap scaledPixmap(const QSize &size, QIcon::Mode mode, QIcon::State, qreal scale) override
    {
        const auto palette = QApplication::palette();
        const bool small = !compact.isEmpty() && (regular.isEmpty() || qMin(size.width(), size.height()) / scale < 22);
        const auto key = QStringLiteral("swatch-breeze/%1/%2/%3x%4/%5/%6")
            .arg(name).arg(palette.cacheKey()).arg(size.width()).arg(size.height()).arg(int(mode)).arg(small);
        QPixmap image;
        if (!QPixmapCache::find(key, &image)) {
            image = breezePixmap(small ? compact : regular, size, palette, mode);
            if (!image.isNull())
                QPixmapCache::insert(key, image);
        }
        image.setDevicePixelRatio(scale);
        return image;
    }

private:
    QString name;
    QByteArray compact, regular;
};

inline QIcon breezeIcon(const QString &name)
{
    return QIcon(new BreezeIconEngine(name));
}

}

#endif
