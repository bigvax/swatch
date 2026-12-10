# Swatch

Swatch помогает разрабатывать сайты локально на Linux и Windows. Он следит за файлами
проекта, автоматически компилирует SCSS в CSS и обновляет открытую страницу
в браузере.

## Возможности

- **Сборка SCSS.** Swatch пересобирает CSS при изменении исходников. Можно также
  запустить разовую сборку из терминала.
- **Live Reload.** Браузер обновляет страницу при правках HTML, PHP, шаблонов,
  JavaScript и CSS. При изменении SCSS Swatch дожидается успешной сборки.
  Для Live Reload достаточно открыть сайт через локальный прокси Swatch.
- **Работа в фоне.** Из системного трея можно приостановить, возобновить
  или перезапустить наблюдение, открыть настройки и журнал проекта.
  Пункт «Открыть сайт» передаёт адрес проекта браузеру по умолчанию.
- **Настройки проекта.** Окно Swatch позволяет создать проект, настроить сборку
  SCSS, отступы и карты исходников CSS, постобработку, Live Reload и уведомления.
  Swatch проверяет параметры перед сохранением.
- **Уведомления и журнал.** Swatch сообщает о результате сборки. В журнале можно
  искать по записям и отфильтровать ошибки.
- **Несколько проектов.** У каждого проекта свои настройки. По имени можно
  выбрать, какой проект запустить или остановить.

## Скачать Swatch 0.3.12

| Платформа | Пакеты |
| --- | --- |
| Linux x86-64 | [Пакет .deb](https://github.com/bigvax/swatch/releases/download/v0.3.12/swatch-site_0.3.12-5_amd64.deb) · [Архив .tar.gz](https://github.com/bigvax/swatch/releases/download/v0.3.12/swatch-0.3.12-linux-x86_64-r5.tar.gz) |
| Windows x64 | [Портативный ZIP](https://github.com/bigvax/swatch/releases/download/v0.3.12/swatch-0.3.12-win-x64-r5.zip) · [Установщик Inno Setup](https://github.com/bigvax/swatch/releases/download/v0.3.12/swatch-0.3.12-win-x64-setup-r5.exe) |

[Страница релиза v0.3.12](https://github.com/bigvax/swatch/releases/tag/v0.3.12)

В Windows распакуй ZIP целиком и запусти `Swatch-Tray.exe` либо установи
Swatch через Inno Setup и открой его из меню «Пуск». Dart Sass, Lightning CSS
и Node.js с Autoprefixer входят в обе Windows-сборки.

Swatch проверен на **MS Windows 11 26H2**.

## Рабочие столы Linux

Swatch работает в KDE Plasma, GNOME, Xfce и LXQt, а также в других окружениях.
В GNOME для трея используется AppIndicator, в LXQt — виджет Status Notifier.
В окружениях без совместимого трея статус проекта отображается в системных
уведомлениях. Список проверенных окружений может пополняться.

Swatch проверен на **Ubuntu 26.10 с GNOME, Kubuntu 26.10 с KDE,
Lubuntu 26.10 с LXQt и Xubuntu 26.10 с Xfce**.

Работают значок и меню в трее, журнал проекта, системные уведомления и Live Reload после изменения SCSS.

Swatch можно установить из пакета `.deb` или через `install.sh`.

[Установка, настройка и сборка](doc/README.md) · [История изменений](doc/CHANGELOG.md)
