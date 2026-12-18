#pragma once

#include "project_template.h"
#include <QHeaderView>
#include <QTreeWidget>

namespace swatch {

inline constexpr int ProjectAliasRole = Qt::UserRole;
inline constexpr int ProjectConfigRole = Qt::UserRole + 1;

// Display the current config metadata, but retain the registry key for all
// operations. Project names need not be unique or match the registration key.
inline void populateProjectPicker(QTreeWidget *projects, const QMap<QString, QString> &registered,
                                  bool skipMissing = true)
{
    projects->clear();
    projects->setColumnCount(2);
    projects->setHeaderLabels({"Имя проекта", "Описание"});
    projects->setRootIsDecorated(false);
    projects->setAllColumnsShowFocus(true);
    projects->setSelectionBehavior(QAbstractItemView::SelectRows);
    projects->setUniformRowHeights(true);
    projects->setAlternatingRowColors(true);
    projects->header()->setSectionResizeMode(0, QHeaderView::Interactive);
    projects->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    projects->header()->resizeSection(0, 190);
    for (auto it = registered.cbegin(); it != registered.cend(); ++it) {
        const QString alias = it.key(), path = it.value();
        const bool missing = !QFileInfo(path).isFile();
        if (skipMissing && missing)
            continue;
        QFile file(path);
        QString name = alias, description;
        if (!missing && file.open(QIODevice::ReadOnly)) {
            auto bytes = file.readAll();
            if (bytes.startsWith("\xef\xbb\xbf"))
                bytes.remove(0, 3);
            const auto config = parseConfig(bytes);
            if (json_object_is_type(config.get(), json_type_object)) {
                const QString configured = stringValue(member(config.get(), "name")).trimmed();
                if (!configured.isEmpty())
                    name = configured;
                description = stringValue(member(config.get(), "description")).trimmed();
            }
        }
        if (missing) description = "Нет swatch.json";
        auto *item = new QTreeWidgetItem(projects, {name, description.simplified()});
        if (missing) {
            item->setForeground(0, QColor(128, 128, 128));
            item->setForeground(1, item->foreground(0));
        }
        item->setData(0, ProjectAliasRole, alias);
        item->setData(0, ProjectConfigRole, path);
        const QString tooltip = "<qt>" + name.toHtmlEscaped()
            + (description.isEmpty() ? QString() : "<br>" + description.toHtmlEscaped())
            + "<br>" + QStringLiteral("Идентификатор: ").toHtmlEscaped() + alias.toHtmlEscaped()
            + "<br>" + QDir::toNativeSeparators(path).toHtmlEscaped() + "</qt>";
        item->setToolTip(0, tooltip);
        item->setToolTip(1, tooltip);
    }
    projects->sortItems(0, Qt::AscendingOrder);
    if (projects->topLevelItemCount())
        projects->setCurrentItem(projects->topLevelItem(0));
}

} // namespace swatch
