#pragma once

#include "project_template.h"
#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>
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

inline bool runSettingsCommand(const QStringList &args, const QString &fallback, QString &error)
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

inline QString pickTrayProject(const QString &current)
{
    QDialog dialog;
    dialog.setWindowTitle("Выбор проекта");
    dialog.setWindowIcon(QIcon(QCoreApplication::applicationDirPath() + "/icons/icon.svg"));
    dialog.resize(640, 320);
    auto *layout = new QVBoxLayout(&dialog);
    auto *projects = new QTreeWidget;
    layout->addWidget(projects);
    populateProjectPicker(projects, projectSamples());
    QTreeWidgetItem *first = nullptr;
    for (int i = 0; i < projects->topLevelItemCount(); ++i) {
        auto *item = projects->topLevelItem(i);
        if (QFileInfo(item->data(0, ProjectConfigRole).toString()) == QFileInfo(current)) {
            item->setText(0, item->text(0) + " (текущий)");
            item->setDisabled(true);
        } else if (!first) {
            first = item;
        }
    }
    projects->setCurrentItem(first);
    if (!first)
        layout->insertWidget(0, new QLabel("Нет других проектов со swatch.json."));
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Cancel)->setText("Отмена");
    auto *select = buttons->addButton("Переключить", QDialogButtonBox::AcceptRole);
    select->setEnabled(first != nullptr);
    select->setDefault(true);
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(projects, &QTreeWidget::itemDoubleClicked, select, &QPushButton::click);
    QString chosen;
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        auto *item = projects->currentItem();
        if (!item || item->isDisabled()) return;
        const QString alias = item->data(0, ProjectAliasRole).toString();
        QString error;
        if (!runSettingsCommand({"--check-config", "--", alias}, alias, error)) {
            QMessageBox message(QMessageBox::Warning, "Выбор проекта", error, QMessageBox::Ok, &dialog);
            message.setTextFormat(Qt::PlainText);
            message.exec();
            return;
        }
        chosen = alias;
        dialog.accept();
    });
    return dialog.exec() == QDialog::Accepted ? chosen : QString();
}

} // namespace swatch
