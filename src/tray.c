#define _GNU_SOURCE
#include "tray.h"
#include "breeze_desktop.h"
#include "settings_protocol.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define ITEM_PATH "/StatusNotifierItem"
#define ITEM_IFACE "org.kde.StatusNotifierItem"
#define MENU_PATH "/Menu"
#define MENU_IFACE "com.canonical.dbusmenu"
#define WATCHER "org.kde.StatusNotifierWatcher"
#define WATCHER_PATH "/StatusNotifierWatcher"
#define NOTIFICATIONS "org.freedesktop.Notifications"
#define NOTIFICATIONS_PATH "/org/freedesktop/Notifications"
#define TRAY_ICON "applications-development"
#define DESKTOP_TIMEOUT 1000
#define STOP_ICON "media-playback-stopped"
#define PLAY_ICON "media-playback-playing"
#define URL_ICON "internet-web-browser-symbolic"
#define PROP(name, type) "<property name='" name "' type='" type "' access='read'/>"
#define IN(type) "<arg type='" type "' direction='in'/>"
#define OUT(type) "<arg type='" type "' direction='out'/>"
#define METHOD(name, args) "<method name='" name "'>" args "</method>"
#define SIGNAL(name, args) "<signal name='" name "'>" args "</signal>"

static const char interfaces[] = "<node><interface name='" ITEM_IFACE "'>"
    PROP("Category", "s") PROP("Id", "s") PROP("Title", "s") PROP("Status", "s") PROP("WindowId", "i")
    PROP("IconName", "s") PROP("IconThemePath", "s") PROP("IconPixmap", "a(iiay)")
    PROP("OverlayIconName", "s") PROP("OverlayIconPixmap", "a(iiay)")
    PROP("AttentionIconName", "s") PROP("AttentionIconPixmap", "a(iiay)") PROP("AttentionMovieName", "s")
    PROP("ToolTip", "(sa(iiay)ss)") PROP("Menu", "o") PROP("ItemIsMenu", "b")
    METHOD("Activate", IN("i") IN("i")) METHOD("SecondaryActivate", IN("i") IN("i"))
    METHOD("ContextMenu", IN("i") IN("i")) METHOD("Scroll", IN("i") IN("s"))
    SIGNAL("NewIcon", "") SIGNAL("NewOverlayIcon", "") SIGNAL("NewToolTip", "")
    "</interface><interface name='" MENU_IFACE "'>"
    PROP("Version", "u") PROP("TextDirection", "s") PROP("Status", "s") PROP("IconThemePath", "as")
    METHOD("GetLayout", IN("i") IN("i") IN("as") OUT("u") OUT("(ia{sv}av)"))
    METHOD("GetGroupProperties", IN("ai") IN("as") OUT("a(ia{sv})"))
    METHOD("GetProperty", IN("i") IN("s") OUT("v"))
    METHOD("Event", IN("i") IN("s") IN("v") IN("u"))
    METHOD("EventGroup", IN("a(isvu)") OUT("ai"))
    METHOD("AboutToShow", IN("i") OUT("b"))
    METHOD("AboutToShowGroup", IN("ai") OUT("ai") OUT("ai"))
    SIGNAL("LayoutUpdated", "<arg type='u'/><arg type='i'/>")
    SIGNAL("ItemsPropertiesUpdated", "<arg type='a(ia{sv})'/><arg type='a(ias)'/>")
    "</interface></node>";

enum { ROOT, PROJECT_TITLE, PICK_PROJECT, PROJECT_SEPARATOR, TOGGLE, RESTART, BROWSER, SETTINGS, HISTORY, HELP, SEPARATOR, QUIT, MENU_COUNT, PLAY_MENU_ICON = MENU_COUNT, MENU_ICON_COUNT };
enum { RUNNING = 1, PROXY_READY = 2, INITIALIZED = 4 };
enum { PAUSED_ICON, ACTIVE_ICON, STATE_ICON_COUNT };
static const guint tray_icon_sizes[] = {16, 22, 24, 32};

struct menu_icon {
    GBytes *png;
};

struct tray {
    GMainContext *context;
    GMainLoop *loop;
    GDBusConnection *bus;
    pthread_t worker;
    int actions[2];
    atomic_uint requested_state;
    unsigned state, revision;
    char *name, *description, *url, *config, *fallback, *journal_unit, *history_path;
    GBytes *pixmaps[STATE_ICON_COUNT];
    struct menu_icon menu_icons[MENU_ICON_COUNT];
    char *app_icons[STATE_ICON_COUNT], *info_icon, *error_icon, *notification_owner, *watcher_owner;
    char *icons, *header, *summary, *selection;
    GSubprocess *picker, *popup;
    struct breeze_palette palette;
    bool palette_loaded;

    guint notification_id;
    bool watcher_checked, tray_visible;
};

static bool running(const struct tray *tray)
{
    return (tray->state & RUNNING) != 0;
}

static GVariant *icon_data(GBytes *pixels)
{
    // StatusNotifierItem expects four bytes per pixel in network order: A, R, G, B.
    GVariantBuilder icons;
    g_variant_builder_init(&icons, G_VARIANT_TYPE("a(iiay)"));
    if (pixels) {
        size_t offset = 0;
        for (size_t i = 0; i < G_N_ELEMENTS(tray_icon_sizes); i++) {
            guint width = tray_icon_sizes[i];
            size_t length = width * width * 4;
            g_autoptr(GBytes) slice = g_bytes_new_from_bytes(pixels, offset, length);
            g_variant_builder_add(&icons, "(ii@ay)", width, width,
                                  g_variant_new_from_bytes(G_VARIANT_TYPE("ay"), slice, TRUE));
            offset += length;
        }
    }
    return g_variant_builder_end(&icons);
}

static const char *status_text(const struct tray *tray)
{
    return running(tray) ? "Наблюдение запущено" : "Наблюдение остановлено";
}

static bool desktop_matches(const char *name, const char *alternate);
static void show_popup(struct tray *tray, GVariant *parameters);

static GVariant *item_property(GDBusConnection *connection, const char *sender, const char *path,
                               const char *interface, const char *name, GError **error, gpointer data)
{
    (void)connection;
    (void)sender;
    (void)path;
    (void)interface;
    (void)error;
    struct tray *tray = data;
    GBytes *pixels = tray->pixmaps[running(tray)];
    const char *icon = pixels ? "" : (tray->app_icons[running(tray)] ?: TRAY_ICON);
    if (g_str_equal(name, "IconName"))
        return g_variant_new_string(icon);
    if (g_str_equal(name, "OverlayIconName"))
        return g_variant_new_string(!running(tray) && !pixels && !tray->app_icons[PAUSED_ICON] ? STOP_ICON : "");
    if (g_str_equal(name, "ToolTip")) {
        g_autofree char *text = *tray->summary
            ? g_markup_printf_escaped("%s\n%s", tray->summary, status_text(tray)) : NULL;
        return g_variant_new("(s@a(iiay)ss)", icon, icon_data(pixels), tray->description,
                             text ?: status_text(tray));
    }
    if (g_str_equal(name, "Category"))
        return g_variant_new_string("ApplicationStatus");
    if (g_str_equal(name, "Id") || g_str_equal(name, "Title"))
        return g_variant_new_string(g_str_equal(name, "Id") ? tray->name : tray->description);
    if (g_str_equal(name, "Status"))
        return g_variant_new_string("Active");
    if (g_str_equal(name, "WindowId"))
        return g_variant_new_int32(0);
    if (g_str_equal(name, "Menu"))
        return g_variant_new_object_path(desktop_matches("KDE", NULL) ? "/NO_DBUSMENU" : MENU_PATH);
    if (g_str_equal(name, "ItemIsMenu"))
        return g_variant_new_boolean(false);
    if (g_str_equal(name, "IconPixmap"))
        return icon_data(pixels);
    if (g_str_has_suffix(name, "Pixmap"))
        return icon_data(NULL);
    return g_variant_new_string("");
}

enum desktop_action { OPEN_BROWSER, OPEN_SETTINGS, OPEN_VIEWER, OPEN_TERMINAL, OPEN_ABOUT };

struct desktop_launch {
    struct tray *tray;
    enum desktop_action action;
};

static bool desktop_matches(const char *name, const char *alternate)
{
    const char *desktop = g_getenv("XDG_CURRENT_DESKTOP");
    if (!desktop)
        return false;

    g_auto(GStrv) desktops = g_strsplit(desktop, ":", -1);
    for (size_t i = 0; desktops[i]; i++) {
        if (g_ascii_strcasecmp(desktops[i], name) == 0 ||
            (alternate && g_ascii_strcasecmp(desktops[i], alternate) == 0))
            return true;
    }
    return false;
}

static void open_history_terminal(struct tray *tray);

static void desktop_failed(struct tray *tray, enum desktop_action action)
{
    if (action == OPEN_VIEWER) {
        open_history_terminal(tray);
        return;
    }
    const char *messages[] = {
        [OPEN_BROWSER] = "Не удалось открыть сайт.",
        [OPEN_SETTINGS] = "Не удалось открыть окно настроек.",
        [OPEN_ABOUT] = "Не удалось открыть справку Swatch.",
        [OPEN_TERMINAL] = "Не удалось открыть журнал. Используй команду swatch --logs.",
    };
    const char *message = messages[action];
    fprintf(stderr, "Swatch: %s\n", message);
    if (tray->notification_owner) {
        const char *icon = tray->error_icon ?: "dialog-error";
        g_dbus_connection_call(tray->bus, tray->notification_owner, NOTIFICATIONS_PATH, NOTIFICATIONS, "Notify",
            g_variant_new("(susss@as@a{sv}i)", "Swatch", 0u, icon, tray->description, message,
                          g_variant_new_strv(NULL, 0),
                          g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0), -1),
            NULL, G_DBUS_CALL_FLAGS_NONE, DESKTOP_TIMEOUT, NULL, NULL, NULL);
    }
}

static bool queue_action(struct tray *tray, unsigned char action)
{
    ssize_t result;
    do {
        result = write(tray->actions[1], &action, sizeof action);
    } while (result < 0 && errno == EINTR);
    return result == sizeof action;
}

static void desktop_child_done(GPid pid, gint status, gpointer data)
{
    struct desktop_launch *launch = data;
    g_spawn_close_pid(pid);
    if (launch->action == OPEN_SETTINGS && WIFEXITED(status) && WEXITSTATUS(status) == SWATCH_SETTINGS_APPLY) {
        if (!queue_action(launch->tray, TRAY_APPLY_SETTINGS))
            fprintf(stderr, "Swatch: настройки сохранены, но не удалось запросить перезапуск.\n");
        return;
    }
    g_autoptr(GError) error = NULL;
    if (!g_spawn_check_wait_status(status, &error)) {
        fprintf(stderr, "Swatch: %s\n", error->message);
        desktop_failed(launch->tray, launch->action);
    }
}

// Windows opened from the tray may outlive the watcher. Keep their diagnostics
// out of both the project history pipe and the service's journal stream.
static int desktop_stderr(void)
{
    g_autofree char *dir = g_build_filename(g_get_user_state_dir(), "swatch", NULL);
    if (g_mkdir_with_parents(dir, 0700) != 0)
        return -1;
    g_autofree char *path = g_build_filename(dir, "desktop.log", NULL);
    const int flags = O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    int fd = open(path, flags, 0600);
    if (fd < 0)
        return -1;
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid() || info.st_nlink != 1) {
        close(fd);
        return -1;
    }
    if (info.st_size >= 1024 * 1024) {
        g_autofree char *previous = g_strconcat(path, ".1", NULL);
        if (rename(path, previous) == 0) {
            close(fd);
            fd = open(path, flags | O_EXCL, 0600);
        }
    }
    return fd;
}

static void launch_application(struct tray *tray, char **args, enum desktop_action action)
{
    g_autoptr(GError) error = NULL;
    GPid pid;
    GSpawnFlags flags = G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_DO_NOT_REAP_CHILD;
    int error_fd = desktop_stderr();
    if (error_fd < 0)
        flags |= G_SPAWN_STDERR_TO_DEV_NULL;
    gboolean spawned = g_spawn_async_with_fds(NULL, args, NULL, flags, NULL, NULL, &pid,
                                               -1, -1, error_fd, &error);
    if (error_fd >= 0)
        close(error_fd);
    if (!spawned) {
        fprintf(stderr, "Swatch: %s\n", error->message);
        desktop_failed(tray, action);
        return;
    }
    struct desktop_launch *launch = g_new(struct desktop_launch, 1);
    *launch = (struct desktop_launch){tray, action};
    GSource *source = g_child_watch_source_new(pid);
    g_source_set_callback(source, G_SOURCE_FUNC(desktop_child_done), launch, g_free);
    g_source_attach(source, tray->context);
    g_source_unref(source);
}

static void open_site(struct tray *tray)
{
    char *args[] = {"xdg-open", tray->url, NULL};
    launch_application(tray, args, OPEN_BROWSER);
}

static void launch_desktop_command(struct tray *tray, char **command, enum desktop_action action);

static void open_settings_window(struct tray *tray, bool about)
{
    enum desktop_action action = about ? OPEN_ABOUT : OPEN_SETTINGS;
    g_autofree char *executable = g_file_read_link("/proc/self/exe", NULL);
    g_autofree char *directory = executable ? g_path_get_dirname(executable) : NULL;
    g_autofree char *editor = directory ? g_build_filename(directory, "swatch-settings", NULL) : NULL;
    if (!editor) {
        desktop_failed(tray, action);
        return;
    }
    char *args[] = {editor, about ? "--about" : tray->config,
                    about ? NULL : tray->fallback, "--from-tray", NULL};
    launch_desktop_command(tray, args, action);
}

// A scope keeps the window open independently of the service it is observing.
static void launch_desktop_command(struct tray *tray, char **command, enum desktop_action action)
{
    if (!tray->journal_unit) {
        launch_application(tray, command, action);
        return;
    }

    char *args[32] = {"systemd-run", "--user", "--scope", "--quiet", "--collect", "--expand-environment=no", "--"};
    size_t count = g_strv_length(args);
    for (size_t i = 0; command[i]; i++)
        args[count++] = command[i];
    launch_application(tray, args, action);
}

static void open_history_terminal(struct tray *tray)
{
    static const struct {
        const char *name, *option, *separator;
    } terminals[] = {
        {"qterminal", "-e", NULL},
        {"xdg-terminal-exec", "--", NULL},
        {"ptyxis", "--new-window", "--"},
        {"gnome-terminal", "--", NULL},
        {"kgx", "--", NULL},
        {"konsole", "-e", NULL},
        {"xfce4-terminal", "-x", NULL},
        {"x-terminal-emulator", "-e", NULL},
    };
    const size_t first = desktop_matches("LXQt", "Lubuntu") ? 0 : 1;
    for (size_t offset = 0; offset < G_N_ELEMENTS(terminals); offset++) {
        size_t i = (first + offset) % G_N_ELEMENTS(terminals);
        g_autofree char *terminal = g_find_program_in_path(terminals[i].name);
        if (!terminal)
            continue;
        char *args[16] = {terminal, (char *)terminals[i].option};
        size_t count = 2;
        if (terminals[i].separator)
            args[count++] = (char *)terminals[i].separator;
        if (tray->journal_unit) {
            char *journal[] = {"journalctl", "--user", "--unit", tray->journal_unit,
                               "--lines=100", "--follow", "--no-pager", NULL};
            memcpy(args + count, journal, sizeof journal);
        } else {
            char *tail[] = {"tail", "-n", "100", "-F", "--", tray->history_path, NULL};
            memcpy(args + count, tail, sizeof tail);
        }
        launch_desktop_command(tray, args, OPEN_TERMINAL);
        return;
    }
    fprintf(stderr, "Swatch: терминал не найден в PATH.\n");
    desktop_failed(tray, OPEN_TERMINAL);
}

static void open_history(struct tray *tray)
{
    g_autofree char *executable = g_file_read_link("/proc/self/exe", NULL);
    g_autofree char *directory = executable ? g_path_get_dirname(executable) : NULL;
    g_autofree char *viewer = directory ? g_build_filename(directory, "swatch-log", NULL) : NULL;
    if (!viewer || !g_file_test(viewer, G_FILE_TEST_IS_EXECUTABLE)) {
        open_history_terminal(tray);
        return;
    }

    char *args[12] = {viewer, "--project", tray->description, "--project-config", tray->config};
    size_t count = 5;
    if (tray->journal_unit) {
        args[count++] = "--unit";
        args[count++] = tray->journal_unit;
    }
    if (tray->history_path) {
        args[count++] = "--file";
        args[count++] = tray->history_path;
    }
    if (!tray->journal_unit)
        args[count] = "--managed-file";
    launch_desktop_command(tray, args, OPEN_VIEWER);
}

static void item_call(GDBusConnection *connection, const char *sender, const char *path,
                      const char *interface, const char *method, GVariant *parameters,
                      GDBusMethodInvocation *reply, gpointer data)
{
    (void)connection;
    (void)sender;
    (void)path;
    (void)interface;
    (void)parameters;
    struct tray *tray = data;
    if (g_str_equal(method, "ContextMenu"))
        show_popup(tray, parameters);
    else if (g_str_equal(method, "Activate") && (tray->state & PROXY_READY))
        open_site(tray);
    g_dbus_method_invocation_return_value(reply, NULL);
}

static GVariant *menu_property(GDBusConnection *connection, const char *sender, const char *path,
                               const char *interface, const char *name, GError **error, gpointer data)
{
    (void)connection;
    (void)sender;
    (void)path;
    (void)interface;
    (void)error;
    (void)data;
    if (g_str_equal(name, "Version"))
        return g_variant_new_uint32(4);
    if (g_str_equal(name, "IconThemePath"))
        return g_variant_new_strv(NULL, 0);
    return g_variant_new_string(g_str_equal(name, "Status") ? "normal" : "ltr");
}

static bool menu_enabled(const struct tray *tray, int id)
{
    if (id == PROJECT_TITLE)
        return false;
    if (id == RESTART)
        return running(tray);
    if (id == BROWSER)
        return (tray->state & PROXY_READY) != 0;
    if (id == HISTORY)
        return tray->journal_unit || tray->history_path;
    return true;
}

static void reload_menu_icons(struct tray *tray);

static void menu_layout_updated(struct tray *tray)
{
    g_dbus_connection_emit_signal(tray->bus, NULL, MENU_PATH, MENU_IFACE, "LayoutUpdated",
                                 g_variant_new("(ui)", ++tray->revision, ROOT), NULL);
}

static const char *const menu_names[MENU_ICON_COUNT] = {
        [PROJECT_TITLE] = "folder-open", [PICK_PROJECT] = "project-open", [TOGGLE] = "media-playback-stopped", [PLAY_MENU_ICON] = "media-playback-playing",
        [RESTART] = "view-refresh", [BROWSER] = "globe", [SETTINGS] = "configure",
        [HISTORY] = "view-list-text", [HELP] = "help-about", [QUIT] = "application-exit",
    };

static const char *menu_label(const struct tray *tray, int id)
{
    const char *labels[MENU_COUNT] = {
        [PROJECT_TITLE] = tray->header, [PICK_PROJECT] = "Выбор проекта",
        [TOGGLE] = running(tray) ? "Остановить" : "Запустить", [RESTART] = "Перезапустить",
        [BROWSER] = "Открыть сайт", [SETTINGS] = "Настройки", [HISTORY] = "Журнал проекта",
        [HELP] = "О программе", [QUIT] = "Выход"
    };
    return labels[id];
}

static GVariant *entry_property(const struct tray *tray, int id, const char *name)
{
    if (id == ROOT)
        return g_str_equal(name, "children-display") ? g_variant_new_string("submenu") : NULL;
    if (id == PROJECT_TITLE && g_str_equal(name, "tooltip") && *tray->summary)
        return g_variant_new_string(tray->summary);
    if (id == SEPARATOR || id == PROJECT_SEPARATOR)
        return g_str_equal(name, "type") ? g_variant_new_string("separator") : NULL;
    static const char *const theme_icons[MENU_ICON_COUNT] = {
        [PROJECT_TITLE] = "folder-open", [PICK_PROJECT] = "project-open", [TOGGLE] = STOP_ICON, [PLAY_MENU_ICON] = PLAY_ICON, [RESTART] = "view-refresh",
        [BROWSER] = URL_ICON, [SETTINGS] = "configure", [HISTORY] = "view-list-text",
        [HELP] = "help-about", [QUIT] = "application-exit"
    };
    if (id < 0 || id >= MENU_COUNT || !menu_label(tray, id))
        return NULL;
    if (g_str_equal(name, "label"))
        return g_variant_new_string(menu_label(tray, id));
    int index = id == TOGGLE && !running(tray) ? PLAY_MENU_ICON : id;
    const struct menu_icon *icon = &tray->menu_icons[index];
    if (g_str_equal(name, "icon-name"))
        return g_variant_new_string(icon->png ? "" : theme_icons[index]);
    if (g_str_equal(name, "icon-data") && icon->png)
        return g_variant_new_from_bytes(G_VARIANT_TYPE("ay"), icon->png, TRUE);
    if (g_str_equal(name, "enabled"))
        // Keep the title readable. The event handler still rejects clicks on it.
        return g_variant_new_boolean(id == PROJECT_TITLE || menu_enabled(tray, id));
    return NULL;
}

static GVariant *entry_properties(const struct tray *tray, int id, GVariant *requested)
{
    GVariantBuilder properties;
    g_variant_builder_init(&properties, G_VARIANT_TYPE_VARDICT);
    const char *names[] = {"children-display", "type", "label", "icon-name", "icon-data", "enabled", "tooltip"};
    for (size_t i = 0; i < G_N_ELEMENTS(names); i++) {
        bool included = g_variant_n_children(requested) == 0;
        GVariantIter it;
        const char *name;
        g_variant_iter_init(&it, requested);
        while (!included && g_variant_iter_next(&it, "&s", &name))
            included = g_str_equal(name, names[i]);
        GVariant *value = included ? entry_property(tray, id, names[i]) : NULL;
        if (value)
            g_variant_builder_add(&properties, "{sv}", names[i], value);
    }
    return g_variant_builder_end(&properties);
}

static void menu_icon_properties_updated(struct tray *tray)
{
    GVariantBuilder updated, removed;
    g_variant_builder_init(&updated, G_VARIANT_TYPE("a(ia{sv})"));
    g_variant_builder_init(&removed, G_VARIANT_TYPE("a(ias)"));
    const char *names[] = {"icon-name", "icon-data"};
    g_autoptr(GVariant) requested = g_variant_ref_sink(g_variant_new_strv(names, G_N_ELEMENTS(names)));
    for (int id = PROJECT_TITLE; id < MENU_COUNT; ++id) {
        if (id == SEPARATOR || id == PROJECT_SEPARATOR)
            continue;
        GVariant *properties = entry_properties(tray, id, requested);
        g_autoptr(GVariant) png = g_variant_lookup_value(properties, "icon-data", G_VARIANT_TYPE("ay"));
        if (!png) {
            const char *missing[] = {"icon-data", NULL};
            g_variant_builder_add(&removed, "(i^as)", id, missing);
        }
        g_variant_builder_add(&updated, "(i@a{sv})", id, properties);
    }
    g_dbus_connection_emit_signal(tray->bus, NULL, MENU_PATH, MENU_IFACE, "ItemsPropertiesUpdated",
        g_variant_new("(a(ia{sv})a(ias))", &updated, &removed), NULL);
}

static GVariant *layout(const struct tray *tray, int id, int depth, GVariant *names)
{
    GVariantBuilder children;
    g_variant_builder_init(&children, G_VARIANT_TYPE("av"));
    for (int child = 1; id == ROOT && depth != 0 && child < MENU_COUNT; child++)
        g_variant_builder_add(&children, "v", layout(tray, child, 0, names));
    return g_variant_new("(i@a{sv}av)", id, entry_properties(tray, id, names), &children);
}

static void picker_done(GObject *source, GAsyncResult *result, gpointer data)
{
    struct tray *tray = data;
    g_autofree char *alias = NULL;
    g_autoptr(GError) error = NULL;
    if (!g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &alias, NULL, &error) ||
        !g_subprocess_get_successful(G_SUBPROCESS(source))) {
        fprintf(stderr, "Swatch: %s\n", error ? error->message : "Не удалось выбрать проект.");
    } else if (alias && *alias) {
        g_atomic_pointer_set(&tray->selection, g_steal_pointer(&alias));
        if (!queue_action(tray, TRAY_SWITCH))
            g_free(tray_take_selection(tray));
    }
    g_clear_object(&tray->picker);
}

char *tray_take_selection(struct tray *tray)
{
    return g_atomic_pointer_exchange(&tray->selection, NULL);
}

static void pick_project(struct tray *tray)
{
    if (tray->picker || g_atomic_pointer_get(&tray->selection)) return;
    g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
    if (!exe) return;
    g_autofree char *dir = g_path_get_dirname(exe);
    g_autofree char *editor = g_build_filename(dir, "swatch-settings", NULL);
    g_autoptr(GError) error = NULL;
    tray->picker = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, &error,
                                    editor, "--pick-project", tray->config, NULL);
    if (!tray->picker) {
        fprintf(stderr, "Swatch: %s\n", error->message);
        return;
    }
    g_subprocess_communicate_utf8_async(tray->picker, NULL, NULL, picker_done, tray);
}

static bool activate(struct tray *tray, gint id, const char *event)
{
    if (id < ROOT || id >= MENU_COUNT)
        return false;
    if (!g_str_equal(event, "clicked") || !menu_enabled(tray, id))
        return true;
    if (id == PICK_PROJECT)
        pick_project(tray);
    else if (id == BROWSER)
        open_site(tray);
    else if (id == SETTINGS)
        open_settings_window(tray, false);
    else if (id == HELP)
        open_settings_window(tray, true);
    else if (id == HISTORY)
        open_history(tray);
    else {
        unsigned char action = TRAY_NONE;
        if (id == TOGGLE)
            action = running(tray) ? TRAY_STOP : TRAY_START;
        else if (id == RESTART)
            action = TRAY_RESTART;
        else if (id == QUIT)
            action = TRAY_EXIT;
        if (action != TRAY_NONE && !queue_action(tray, action))
            fprintf(stderr, "Swatch: не удалось передать команду из меню.\n");
    }
    return true;
}

static void popup_done(GObject *source, GAsyncResult *result, gpointer data)
{
    struct tray *tray = data;
    GSubprocess *popup = G_SUBPROCESS(source);
    if (g_subprocess_wait_finish(popup, result, NULL) && g_subprocess_get_if_exited(popup)) {
        int id = PICK_PROJECT + g_subprocess_get_exit_status(popup) - 10;
        if (id >= PICK_PROJECT && id < MENU_COUNT)
            activate(tray, id, "clicked");
    }
    g_clear_object(&tray->popup);
}

static void show_popup(struct tray *tray, GVariant *parameters)
{
    if (tray->popup) return;
    int x, y;
    g_variant_get(parameters, "(ii)", &x, &y);
    g_autofree char *editor = g_build_filename(tray->icons, "..", "swatch-settings", NULL);
    g_autofree char *px = g_strdup_printf("%d", x);
    g_autofree char *py = g_strdup_printf("%d", y);
    const char *args[7 + 3 * MENU_COUNT] = {editor, "--tray-menu", px, py,
                                            tray->name + strlen("swatch-"), tray->summary};
    int n = 6;
    for (int id = PICK_PROJECT; id < MENU_COUNT; ++id) {
        const char *label = menu_label(tray, id);
        args[n++] = label ? label : "";
        args[n++] = label ? menu_names[id == TOGGLE && !running(tray) ? PLAY_MENU_ICON : id] : "";
        args[n++] = menu_enabled(tray, id) ? "1" : "0";
    }
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
    // Standalone Wayland popups have no parent surface to anchor to.
    if (g_getenv("WAYLAND_DISPLAY") && g_getenv("DISPLAY"))
        g_subprocess_launcher_setenv(launcher, "QT_QPA_PLATFORM", "xcb", TRUE);
    g_autoptr(GError) error = NULL;
    tray->popup = g_subprocess_launcher_spawnv(launcher, args, &error);
    if (tray->popup)
        g_subprocess_wait_async(tray->popup, NULL, popup_done, tray);
    else
        fprintf(stderr, "Swatch: %s\n", error->message);
}

static void menu_call(GDBusConnection *connection, const char *sender, const char *path,
                      const char *interface, const char *method, GVariant *parameters,
                      GDBusMethodInvocation *reply, gpointer data)
{
    (void)connection;
    (void)sender;
    (void)path;
    (void)interface;
    struct tray *tray = data;
    GVariant *result = NULL;
    if (g_str_equal(method, "GetLayout")) {
        gint id, depth;
        GVariant *names;
        g_variant_get(parameters, "(ii@as)", &id, &depth, &names);
        result = g_variant_new("(u@(ia{sv}av))", tray->revision, layout(tray, id, depth, names));
        g_variant_unref(names);
    } else if (g_str_equal(method, "GetGroupProperties")) {
        GVariant *ids, *names;
        g_variant_get(parameters, "(@ai@as)", &ids, &names);
        GVariantBuilder entries;
        g_variant_builder_init(&entries, G_VARIANT_TYPE("a(ia{sv})"));
        if (g_variant_n_children(ids) == 0) {
            for (int id = ROOT; id < MENU_COUNT; id++)
                g_variant_builder_add(&entries, "(i@a{sv})", id, entry_properties(tray, id, names));
        } else {
            GVariantIter it;
            gint id;
            g_variant_iter_init(&it, ids);
            while (g_variant_iter_next(&it, "i", &id))
                if (id >= ROOT && id < MENU_COUNT)
                    g_variant_builder_add(&entries, "(i@a{sv})", id, entry_properties(tray, id, names));
        }
        result = g_variant_new("(a(ia{sv}))", &entries);
        g_variant_unref(ids);
        g_variant_unref(names);
    } else if (g_str_equal(method, "GetProperty")) {
        gint id;
        const char *name;
        g_variant_get(parameters, "(i&s)", &id, &name);
        GVariant *value = entry_property(tray, id, name);
        if (!value) {
            g_dbus_method_invocation_return_dbus_error(reply, MENU_IFACE ".UnknownProperty", name);
            return;
        }
        result = g_variant_new("(v)", value);
    } else if (g_str_equal(method, "Event")) {
        gint id;
        guint32 timestamp;
        const char *event;
        GVariant *extra;
        g_variant_get(parameters, "(i&s@vu)", &id, &event, &extra, &timestamp);
        activate(tray, id, event);
        g_variant_unref(extra);
    } else if (g_str_equal(method, "EventGroup")) {
        GVariantIter *events;
        GVariantBuilder invalid;
        gint id;
        guint32 timestamp;
        const char *event;
        GVariant *extra;
        g_variant_builder_init(&invalid, G_VARIANT_TYPE("ai"));
        g_variant_get(parameters, "(a(isvu))", &events);
        while (g_variant_iter_next(events, "(i&s@vu)", &id, &event, &extra, &timestamp)) {
            if (!activate(tray, id, event))
                g_variant_builder_add(&invalid, "i", id);
            g_variant_unref(extra);
        }
        g_variant_iter_free(events);
        result = g_variant_new("(ai)", &invalid);
    } else if (g_str_equal(method, "AboutToShow")) {
        result = g_variant_new("(b)", false);
    } else if (g_str_equal(method, "AboutToShowGroup")) {
        GVariant *empty = g_variant_new_array(G_VARIANT_TYPE_INT32, NULL, 0);
        result = g_variant_new("(@ai@ai)", g_variant_ref(empty), empty);
    }
    g_dbus_method_invocation_return_value(reply, result);
}

static void close_status(struct tray *tray)
{
    if (!tray->notification_id)
        return;
    // Wait for the desktop to receive the close before disconnecting on exit.
    g_autoptr(GVariant) result = g_dbus_connection_call_sync(tray->bus, tray->notification_owner,
        NOTIFICATIONS_PATH, NOTIFICATIONS, "CloseNotification",
        g_variant_new("(u)", tray->notification_id), G_VARIANT_TYPE_UNIT,
        G_DBUS_CALL_FLAGS_NONE, DESKTOP_TIMEOUT, NULL, NULL);
    tray->notification_id = 0;
}

static void update_status(struct tray *tray)
{
    if (tray->tray_visible) {
        close_status(tray);
        return;
    }
    if (!tray->watcher_checked || !tray->notification_owner || !(tray->state & INITIALIZED))
        return;

    GVariantBuilder hints;
    g_variant_builder_init(&hints, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&hints, "{sv}", "resident", g_variant_new_boolean(TRUE));
    const char *icon = tray->info_icon ?: "dialog-information";
    g_autoptr(GVariant) result = g_dbus_connection_call_sync(tray->bus, tray->notification_owner,
        NOTIFICATIONS_PATH, NOTIFICATIONS, "Notify",
        g_variant_new("(susss@as@a{sv}i)", "Swatch", tray->notification_id, icon,
                      tray->description, status_text(tray), g_variant_new_strv(NULL, 0),
                      g_variant_builder_end(&hints), 0),
        G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, DESKTOP_TIMEOUT, NULL, NULL);
    if (result)
        g_variant_get(result, "(u)", &tray->notification_id);
}

static bool watcher_has_host(struct tray *tray)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(tray->bus, tray->watcher_owner, WATCHER_PATH,
        "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", WATCHER, "IsStatusNotifierHostRegistered"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, DESKTOP_TIMEOUT, NULL, &error);
    // Some compatible watchers implement registration without exporting this property.
    if (!reply)
        return g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY) ||
               g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD) ||
               g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS);
    g_autoptr(GVariant) value = NULL;
    g_variant_get(reply, "(v)", &value);
    return g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(value);
}

static void watcher_available(GDBusConnection *bus, const char *name, const char *owner, gpointer data)
{
    (void)name;
    struct tray *tray = data;
    g_free(tray->watcher_owner);
    tray->watcher_owner = g_strdup(owner);
    tray->watcher_checked = true;
    tray->tray_visible = watcher_has_host(tray);
    // Registration is asynchronous because the desktop can read our item during the call.
    g_dbus_connection_call(bus, owner, WATCHER_PATH, WATCHER, "RegisterStatusNotifierItem",
                           g_variant_new("(s)", g_dbus_connection_get_unique_name(bus)), NULL,
                           G_DBUS_CALL_FLAGS_NONE, DESKTOP_TIMEOUT, NULL, NULL, NULL);
    update_status(tray);
}

static void watcher_gone(GDBusConnection *bus, const char *name, gpointer data)
{
    (void)bus;
    (void)name;
    struct tray *tray = data;
    g_clear_pointer(&tray->watcher_owner, g_free);
    tray->watcher_checked = true;
    tray->tray_visible = false;
    update_status(tray);
}

static void host_changed(GDBusConnection *bus, const char *sender, const char *path,
                         const char *interface, const char *signal, GVariant *parameters, gpointer data)
{
    (void)bus;
    (void)path;
    (void)interface;
    (void)parameters;
    struct tray *tray = data;
    if (g_strcmp0(sender, tray->watcher_owner) != 0 ||
        (!g_str_equal(signal, "StatusNotifierHostRegistered") &&
         !g_str_equal(signal, "StatusNotifierHostUnregistered") &&
         !g_str_equal(signal, "PropertiesChanged")))
        return;
    bool visible = watcher_has_host(tray);
    if (visible != tray->tray_visible) {
        tray->tray_visible = visible;
        update_status(tray);
    }
}

static void notifications_available(GDBusConnection *bus, const char *name, const char *owner, gpointer data)
{
    (void)bus;
    (void)name;
    struct tray *tray = data;
    g_free(tray->notification_owner);
    tray->notification_owner = g_strdup(owner);
    tray->notification_id = 0;
    update_status(tray);
}

static void notifications_gone(GDBusConnection *bus, const char *name, gpointer data)
{
    (void)bus;
    (void)name;
    struct tray *tray = data;
    g_clear_pointer(&tray->notification_owner, g_free);
    tray->notification_id = 0;
}

static void desktop_settings_changed(GDBusConnection *connection, const char *sender, const char *path,
                                     const char *interface, const char *signal, GVariant *parameters, gpointer data)
{
    (void)connection;
    (void)sender;
    (void)path;
    (void)signal;
    if (g_str_equal(interface, BREEZE_XFCONF) && !breeze_xfce_theme_changed(parameters))
        return;
    reload_menu_icons(data);
}

static void gtk_settings_changed(GSettings *settings, const gchar *key, gpointer data)
{
    (void)settings;
    if (g_str_equal(key, "gtk-theme") || g_str_equal(key, "color-scheme"))
        reload_menu_icons(data);
}

static void kde_settings_changed(GFileMonitor *monitor, GFile *file, GFile *other,
                                 GFileMonitorEvent event, gpointer data)
{
    (void)monitor;
    (void)file;
    (void)other;
    if (event == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT || event == G_FILE_MONITOR_EVENT_CREATED ||
        event == G_FILE_MONITOR_EVENT_RENAMED || event == G_FILE_MONITOR_EVENT_MOVED_IN)
        reload_menu_icons(data);
}

static void *serve_tray(void *data)
{
    static const GDBusInterfaceVTable item = {.method_call = item_call, .get_property = item_property};
    static const GDBusInterfaceVTable menu = {.method_call = menu_call, .get_property = menu_property};
    struct tray *tray = data;
    g_main_context_push_thread_default(tray->context);
    GError *error = NULL;
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(interfaces, &error);
    gchar *address = node ? g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, &error) : NULL;
    if (address)
        tray->bus = g_dbus_connection_new_for_address_sync(address,
            G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
            NULL, NULL, &error);
    g_free(address);
    guint item_id = tray->bus ? g_dbus_connection_register_object(tray->bus, ITEM_PATH,
                            node->interfaces[0], &item, tray, NULL, &error) : 0;
    guint menu_id = item_id ? g_dbus_connection_register_object(tray->bus, MENU_PATH,
                            node->interfaces[1], &menu, tray, NULL, &error) : 0;
    if (menu_id) {
        reload_menu_icons(tray);
        guint appearance = g_dbus_connection_signal_subscribe(tray->bus, BREEZE_PORTAL, BREEZE_PORTAL_SETTINGS,
            "SettingChanged", BREEZE_PORTAL_PATH, BREEZE_APPEARANCE, G_DBUS_SIGNAL_FLAGS_NONE,
            desktop_settings_changed, tray, NULL);
        guint xfconf = breeze_watch_xfce_theme(tray->bus, desktop_settings_changed, tray);
        g_autoptr(GSettings) gtk = breeze_gtk_settings();
        if (gtk) {
            g_signal_connect(gtk, "changed", G_CALLBACK(gtk_settings_changed), tray);
            // GSettings only emits "changed" for keys that have been read with the handler connected.
            g_autoptr(GSettingsSchema) schema = NULL;
            g_object_get(gtk, "settings-schema", &schema, NULL);
            const char *keys[] = {"gtk-theme", "color-scheme"};
            for (size_t i = 0; i < G_N_ELEMENTS(keys); ++i) {
                if (g_settings_schema_has_key(schema, keys[i])) {
                    g_autoptr(GVariant) current = g_settings_get_value(gtk, keys[i]);
                }
            }
        }
        g_autoptr(GFileMonitor) kde = NULL;
        if (desktop_matches("KDE", NULL)) {
            g_autoptr(GFile) config = g_file_new_build_filename(g_get_user_config_dir(), "kdeglobals", NULL);
            kde = g_file_monitor_file(config, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
            if (kde)
                g_signal_connect(kde, "changed", G_CALLBACK(kde_settings_changed), tray);
        }

        guint host_events = g_dbus_connection_signal_subscribe(tray->bus, WATCHER, WATCHER, NULL,
            WATCHER_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE, host_changed, tray, NULL);
        guint properties = g_dbus_connection_signal_subscribe(tray->bus, WATCHER,
            "org.freedesktop.DBus.Properties", "PropertiesChanged", WATCHER_PATH, WATCHER,
            G_DBUS_SIGNAL_FLAGS_NONE, host_changed, tray, NULL);
        guint watcher = g_bus_watch_name_on_connection(tray->bus, WATCHER, G_BUS_NAME_WATCHER_FLAGS_NONE,
            watcher_available, watcher_gone, tray, NULL);
        guint notifications = g_bus_watch_name_on_connection(tray->bus, NOTIFICATIONS,
            G_BUS_NAME_WATCHER_FLAGS_AUTO_START, notifications_available, notifications_gone, tray, NULL);
        g_autofree char *preference = g_build_filename(g_get_user_config_dir(), "swatch", "updates.enabled", NULL);
        if (g_file_test(preference, G_FILE_TEST_IS_REGULAR)) {
            g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
            g_autofree char *dir = exe ? g_path_get_dirname(exe) : NULL;
            if (dir) {
                g_autofree char *editor = g_build_filename(dir, "swatch-settings", NULL);
                char *args[] = {editor, "--auto-update-check", NULL};
                launch_desktop_command(tray, args, OPEN_ABOUT);
            }
        }
        g_main_loop_run(tray->loop);
        if (tray->popup) {
            g_subprocess_force_exit(tray->popup);
            while (tray->popup)
                g_main_context_iteration(tray->context, TRUE);
        }
        if (tray->picker) {
            g_subprocess_force_exit(tray->picker);
            while (tray->picker)
                g_main_context_iteration(tray->context, TRUE);
        }
        close_status(tray);
        g_bus_unwatch_name(notifications);
        g_bus_unwatch_name(watcher);
        if (kde)
            g_file_monitor_cancel(kde);
        if (xfconf)
            g_dbus_connection_signal_unsubscribe(tray->bus, xfconf);
        g_dbus_connection_signal_unsubscribe(tray->bus, appearance);
        g_dbus_connection_signal_unsubscribe(tray->bus, properties);
        g_dbus_connection_signal_unsubscribe(tray->bus, host_events);
        g_dbus_connection_unregister_object(tray->bus, menu_id);
    }
    if (item_id)
        g_dbus_connection_unregister_object(tray->bus, item_id);
    if (tray->bus) {
        // Let the menu host receive the reply to its Quit event.
        g_dbus_connection_flush_sync(tray->bus, NULL, NULL);
        g_dbus_connection_close_sync(tray->bus, NULL, NULL);
        g_clear_object(&tray->bus);
    }
    if (node)
        g_dbus_node_info_unref(node);
    if (error) {
        fprintf(stderr, "Значок Swatch недоступен: %s\n", error->message);
        g_error_free(error);
    }
    g_main_context_pop_thread_default(tray->context);
    return NULL;
}

static gboolean update_item(gpointer data)
{
    struct tray *tray = data;
    unsigned state = atomic_load(&tray->requested_state);
    if (tray->state == state)
        return G_SOURCE_REMOVE;
    bool change_state = ((tray->state ^ state) & (INITIALIZED | RUNNING)) != 0;
    tray->state = state;
    if (tray->bus) {
        if (change_state) {
            g_dbus_connection_emit_signal(tray->bus, NULL, ITEM_PATH, ITEM_IFACE, "NewIcon", NULL, NULL);
            if (!tray->pixmaps[PAUSED_ICON] || !tray->pixmaps[ACTIVE_ICON])
                g_dbus_connection_emit_signal(tray->bus, NULL, ITEM_PATH, ITEM_IFACE, "NewOverlayIcon", NULL, NULL);
            g_dbus_connection_emit_signal(tray->bus, NULL, ITEM_PATH, ITEM_IFACE, "NewToolTip", NULL, NULL);
            update_status(tray);
        }
        menu_layout_updated(tray);
    }
    return G_SOURCE_REMOVE;
}

static gboolean quit_loop(gpointer data)
{
    struct tray *tray = data;
    g_main_loop_quit(tray->loop);
    return G_SOURCE_REMOVE;
}

static void on_tray_thread(struct tray *tray, GSourceFunc callback)
{
    GSource *source = g_idle_source_new();
    g_source_set_callback(source, callback, tray, NULL);
    g_source_attach(source, tray->context);
    g_source_unref(source);
}

// GdkPixbuf is optional. Without its SVG loader, pass SVG paths to the desktop.
struct icon_renderer {
    GObject *(*load)(const char *, int, int, gboolean, GError **);
    GObject *(*load_stream)(GInputStream *, int, int, gboolean, GCancellable *, GError **);
    gboolean (*png)(GObject *, gchar **, gsize *, const char *, char **, char **, GError **);
};

static GBytes *render_menu_png(const struct icon_renderer *renderer, const char *path, int size,
                               const struct breeze_palette *palette)
{
    g_autofree char *svg = NULL;
    if (!path || !renderer->load_stream || !renderer->png || !g_file_get_contents(path, &svg, NULL, NULL))
        return NULL;
    g_autofree char *themed = breeze_recolor(svg, palette);
    g_autoptr(GInputStream) stream = g_memory_input_stream_new_from_data(themed ?: svg, -1, NULL);
    g_autoptr(GObject) image = renderer->load_stream(stream, size, size, TRUE, NULL, NULL);
    if (!image)
        return NULL;
    g_autofree gchar *pixels = NULL;
    gsize length = 0;
    if (!renderer->png(image, &pixels, &length, "png", NULL, NULL, NULL))
        return NULL;
    return g_bytes_new_take(g_steal_pointer(&pixels), length);
}

static GBytes *render_tray_pixmaps(const struct icon_renderer *renderer, const char *path)
{
    if (!path || !renderer->load)
        return NULL;
    g_autoptr(GByteArray) output = g_byte_array_new();
    for (size_t i = 0; i < G_N_ELEMENTS(tray_icon_sizes); i++) {
        guint size = tray_icon_sizes[i];
        g_autoptr(GObject) image = renderer->load(path, (int)size, (int)size, TRUE, NULL);
        if (!image)
            return NULL;
        const guint8 *pixels = NULL;
        int channels, stride, width, height;
        g_object_get(image, "pixels", &pixels, "n-channels", &channels, "rowstride", &stride,
                     "width", &width, "height", &height, NULL);
        if (!pixels || (channels != 3 && channels != 4) || width != (int)size || height != (int)size)
            return NULL;

        for (guint y = 0; y < size; y++) {
            const guint8 *pixel = pixels + y * stride;
            for (guint x = 0; x < size; x++, pixel += channels) {
                guint8 argb[] = {channels == 4 ? pixel[3] : 255, pixel[0], pixel[1], pixel[2]};
                g_byte_array_append(output, argb, sizeof argb);
            }
        }
    }
    return g_byte_array_free_to_bytes(g_steal_pointer(&output));
}

static char *icon_path(const char *directory, const char *filename)
{
    g_autofree char *path = g_build_filename(directory, filename, NULL);
    return g_file_test(path, G_FILE_TEST_IS_REGULAR) ? g_steal_pointer(&path) : NULL;
}

static void *open_icon_renderer(struct icon_renderer *renderer)
{
    // GdkPixbuf registers persistent GTypes, so it must stay mapped.
    void *library = dlopen("libgdk_pixbuf-2.0.so.0", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    if (library) {
        renderer->load = dlsym(library, "gdk_pixbuf_new_from_file_at_scale");
        renderer->load_stream = dlsym(library, "gdk_pixbuf_new_from_stream_at_scale");
        renderer->png = dlsym(library, "gdk_pixbuf_save_to_bufferv");
    }
    return library;
}

static void load_app_icons(struct tray *tray)
{
    struct icon_renderer renderer = {0};
    void *library = open_icon_renderer(&renderer);
    const char *app_svgs[] = {"swatch-s.svg", "icon.svg"};
    for (size_t i = 0; i < STATE_ICON_COUNT; i++) {
        tray->app_icons[i] = icon_path(tray->icons, app_svgs[i]);
        tray->pixmaps[i] = render_tray_pixmaps(&renderer, tray->app_icons[i]);
    }
    if (library)
        dlclose(library);
}

static void reload_menu_icons(struct tray *tray)
{
    if (!tray->icons)
        return;
    const struct breeze_palette palette = breeze_desktop_palette(tray->bus);
    if (tray->palette_loaded && memcmp(&palette, &tray->palette, sizeof palette) == 0)
        return;

    const bool initial = !tray->palette_loaded;
    tray->palette = palette;
    tray->palette_loaded = true;
    struct icon_renderer renderer = {0};
    void *library = open_icon_renderer(&renderer);
    const bool compact = desktop_matches("GNOME", NULL);
    g_autofree char *directory = g_build_filename(tray->icons, "breeze", compact ? "16" : "22", NULL);
    for (size_t i = 0; i < MENU_ICON_COUNT; i++) {
        if (!menu_names[i])
            continue;
        struct menu_icon *icon = &tray->menu_icons[i];
        g_clear_pointer(&icon->png, g_bytes_unref);
        g_autofree char *file = g_strconcat(menu_names[i], ".svg", NULL);
        g_autofree char *path = icon_path(directory, file);
        icon->png = render_menu_png(&renderer, path, compact ? 32 : 44, &palette);
    }
    if (library)
        dlclose(library);

    g_autofree char *info = g_build_filename(tray->icons, "breeze", "22", "data-information.svg", NULL);
    g_autofree char *error = g_build_filename(tray->icons, "breeze", "22", "data-error.svg", NULL);
    g_free(tray->info_icon);
    g_free(tray->error_icon);
    tray->info_icon = breeze_notification_uri(info, &palette);
    tray->error_icon = breeze_notification_uri(error, &palette);
    if (!initial) {
        menu_icon_properties_updated(tray);
        menu_layout_updated(tray);
        update_status(tray);
    }
}

static void free_tray(struct tray *tray)
{
    close(tray->actions[0]);
    close(tray->actions[1]);
    g_main_loop_unref(tray->loop);
    g_main_context_unref(tray->context);
    g_free(tray->name);
    g_free(tray->description);
    g_free(tray->header);
    g_free(tray->summary);
    g_free(tray->selection);
    g_free(tray->url);
    g_free(tray->config);
    g_free(tray->fallback);
    g_free(tray->journal_unit);
    g_free(tray->history_path);
    for (size_t i = 0; i < STATE_ICON_COUNT; i++) {
        g_clear_pointer(&tray->pixmaps[i], g_bytes_unref);
        g_free(tray->app_icons[i]);
    }
    for (size_t i = 0; i < MENU_ICON_COUNT; i++) {
        g_clear_pointer(&tray->menu_icons[i].png, g_bytes_unref);
    }
    g_free(tray->watcher_owner);
    g_free(tray->notification_owner);
    g_free(tray->info_icon);
    g_free(tray->error_icon);
    g_free(tray->icons);
    g_free(tray);
}

struct tray *tray_start(const char *project, const char *summary, const char *config, const char *fallback, unsigned port,
                        const char *journal_unit, const char *history_path, const char *icons)
{
    if (!g_getenv("DBUS_SESSION_BUS_ADDRESS") && !g_getenv("DISPLAY") && !g_getenv("WAYLAND_DISPLAY"))
        return NULL;
    int actions[2];
    if (pipe2(actions, O_CLOEXEC | O_NONBLOCK) < 0) {
        perror("Swatch: tray");
        return NULL;
    }
    struct tray *tray = g_new0(struct tray, 1);
    tray->actions[0] = actions[0];
    tray->actions[1] = actions[1];
    tray->context = g_main_context_new();
    tray->loop = g_main_loop_new(tray->context, false);
    tray->revision = 1;
    tray->name = g_strdup_printf("swatch-%s", project);
    tray->description = g_strdup_printf("Swatch — %s", project);
    tray->summary = g_strstrip(g_strdup(summary ?: ""));
    g_strdelimit(tray->summary, "\r\n\t", ' ');
    g_autofree char *title = *tray->summary
        ? g_strdup_printf("%s — %s", project, tray->summary) : g_strdup(project);
    // Native D-Bus menu hosts do their own layout. Supply explicit line
    // breaks at word boundaries, without dropping any of the description.
    char *last_space = NULL;
    glong width = 0;
    for (char *p = title; *p; p = g_utf8_next_char(p)) {
        if (*p == ' ')
            last_space = p;
        if (++width > 42 && last_space) {
            *last_space = '\n';
            width = last_space == p ? 0 : g_utf8_pointer_to_offset(last_space + 1, p) + 1;
            last_space = NULL;
        }
    }
    g_auto(GStrv) parts = g_strsplit(title, "_", -1);
    tray->header = g_strjoinv("__", parts);
    tray->config = g_strdup(config);
    tray->fallback = g_strdup(fallback);
    tray->journal_unit = g_strdup(journal_unit);
    tray->history_path = g_strdup(history_path);
    tray->url = g_strdup_printf("http://localhost:%u", port);
    tray->icons = g_strdup(icons);
    if (tray->icons)
        load_app_icons(tray);
    atomic_init(&tray->requested_state, 0);
    sigset_t blocked, previous;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGINT);
    sigaddset(&blocked, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &blocked, &previous);
    int error = pthread_create(&tray->worker, NULL, serve_tray, tray);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) {
        fprintf(stderr, "Значок Swatch недоступен: %s\n", g_strerror(error));
        free_tray(tray);
        return NULL;
    }
    return tray;
}

void tray_update(struct tray *tray, bool active, bool proxy_ready)
{
    if (tray) {
        atomic_store(&tray->requested_state, INITIALIZED | (active ? RUNNING : 0) | (proxy_ready ? PROXY_READY : 0));
        on_tray_thread(tray, update_item);
    }
}

int tray_fd(const struct tray *tray)
{
    return tray ? tray->actions[0] : -1;
}

enum tray_action tray_read(const struct tray *tray)
{
    unsigned char action;
    ssize_t result;
    do {
        result = read(tray->actions[0], &action, sizeof action);
    } while (result < 0 && errno == EINTR);
    return result == sizeof action ? action : TRAY_NONE;
}

void tray_destroy(struct tray *tray)
{
    if (tray) {
        on_tray_thread(tray, quit_loop);
        pthread_join(tray->worker, NULL);
        free_tray(tray);
    }
}
