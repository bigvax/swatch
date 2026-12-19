#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <event2/http.h>
#include <fts.h>
#include <glib.h>
#include <json-c/json.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "css_format.h"
#include "history.h"
#include "build_tasks.h"
#include "lightning.h"
#include "live.h"
#include "php_log_watch.h"
#include "tray.h"
#include "breeze_desktop.h"

#define STAGING_PREFIX ".swatch-"

static volatile sig_atomic_t stopped;
static int termination_fd = -1;
static const char *sass = "sass";

static void stop(int sig)
{
    (void)sig;
    int saved = errno;
    stopped = 1;
    uint64_t wake = 1;
    ssize_t written = write(termination_fd, &wake, sizeof wake);
    (void)written;
    errno = saved;
}

static void fail(const char *message)
{
    fprintf(stderr, "%s\n", message);
    exit(EXIT_FAILURE);
}

static char *join(const char *directory, const char *name)
{
    char *path;
    if (asprintf(&path, "%s/%s", directory, name) < 0)
        fail("Недостаточно памяти.");
    return path;
}

static char *parent(const char *path)
{
    const char *slash = strrchr(path, '/');
    char *result = slash ? strndup(path, slash == path ? 1 : (size_t)(slash - path)) : strdup(".");
    if (!result)
        fail("Недостаточно памяти.");
    return result;
}

static bool extension(const char *path, const char *suffix)
{
    const char *dot = strrchr(path, '.');
    return dot && strcasecmp(dot, suffix) == 0;
}

static bool mkdirs(const char *path)
{
    if (mkdir(path, 0777) == 0 || errno == EEXIST)
        return true;
    if (errno != ENOENT)
        return false;
    char *above = parent(path);
    bool ready = mkdirs(above);
    free(above);
    return ready && (mkdir(path, 0777) == 0 || errno == EEXIST);
}

static json_object *member(json_object *object, const char *key)
{
    json_object *value = NULL;
    json_object_object_get_ex(object, key, &value);
    return value;
}

static const char *string(json_object *object, const char *key)
{
    json_object *value = member(object, key);
    return json_object_is_type(value, json_type_string) ? json_object_get_string(value) : NULL;
}

static bool enabled(json_object *config, const char *key)
{
    json_object *value = member(config, key);
    return json_object_is_type(value, json_type_object) || json_object_get_boolean(value);
}

static json_object *read_config(const char *path)
{
    json_object *config = json_object_from_file(path);
    if (!json_object_is_type(config, json_type_object)) {
        fprintf(stderr, "%s: %s\n", path, json_util_get_last_err() ?: "ожидается объект JSON");
        exit(EXIT_FAILURE);
    }
    return config;
}

static char *bundled_path(const char *name)
{
    char *executable = realpath("/proc/self/exe", NULL);
    if (!executable)
        return NULL;
    char *directory = parent(executable);
    char *path = join(directory, name);
    free(directory);
    free(executable);
    return path;
}

static char *user_projects_path(void)
{
    const char *home = getenv("XDG_CONFIG_HOME");
    g_autofree char *fallback = NULL;
    if (!home || home[0] != '/') {
        const char *user_home = getenv("HOME");
        home = user_home && user_home[0] == '/' ? (fallback = join(user_home, ".config")) : NULL;
    }
    return home ? join(home, "swatch/projects.json") : NULL;
}

static char *project_config(const char *alias)
{
    char *registry = user_projects_path();
    struct stat info;
    if (!registry || (lstat(registry, &info) == -1 && errno == ENOENT)) {
        char *bundled = bundled_path("projects.json");
        if (bundled) {
            free(registry);
            registry = bundled;
        }
    }
    if (!registry)
        fail("Не удалось найти projects.json. Задай HOME или XDG_CONFIG_HOME.");
    json_object *projects = read_config(registry);
    const char *directory = string(projects, alias);
    if (!directory || directory[0] != '/') {
        fprintf(stderr, "%s: ожидается абсолютный путь для проекта «%s».\n", registry, alias);
        exit(EXIT_FAILURE);
    }
    char *path = join(directory, "swatch.json");
    json_object_put(projects);
    free(registry);
    return path;
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(json_object, json_object_put)

static char *project_template(const char *alias)
{
    g_autoptr(GError) error = NULL;
    g_autofree char *template_path = bundled_path("swatch.default.json");
    g_autofree char *template = NULL;
    if (!template_path)
        fail("Не удалось найти шаблон swatch.json.");
    if (!g_file_get_contents(template_path, &template, NULL, &error))
        fail(error->message);
    const char marker[] = "\"@PROJECT@\"";
    const char *name = strstr(template, marker);
    if (!name)
        fail("В шаблоне swatch.json отсутствует поле имени проекта.");
    g_autoptr(json_object) encoded = json_object_new_string(alias);
    g_autofree char *prefix = g_strndup(template, (gsize)(name - template));
    return g_strconcat(prefix,
        json_object_to_json_string_ext(encoded, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE),
        name + sizeof marker - 1, NULL);
}

static int init_project_locked(const char *alias, const char *directory, const char *registry,
                               json_object *custom_config)
{
    struct stat info;
    g_autofree char *registry_target = NULL;
    bool existing = lstat(registry, &info) == 0;
    if (existing) {
        registry_target = realpath(registry, NULL);
        if (!registry_target || stat(registry_target, &info) == -1 || !S_ISREG(info.st_mode)) {
            fprintf(stderr, "%s: ожидается обычный файл списка проектов.\n", registry);
            return EXIT_FAILURE;
        }
    } else if (errno != ENOENT) {
        perror(registry);
        return EXIT_FAILURE;
    }
    g_autofree char *bundled = existing ? NULL : bundled_path("projects.json");
    if (!existing && !bundled)
        fail("Не удалось найти встроенный список проектов.");
    g_autoptr(json_object) projects = read_config(registry_target ?: bundled);
    json_object *entry;
    if (json_object_object_get_ex(projects, alias, &entry)) {
        const char *registered = string(projects, alias);
        g_autofree char *canonical = registered && registered[0] == '/' ? realpath(registered, NULL) : NULL;
        if (g_strcmp0(registered, directory) != 0 && g_strcmp0(canonical, directory) != 0) {
            fprintf(stderr, "%s: имя «%s» уже используется.\n", registry, alias);
            return EXIT_FAILURE;
        }
    }
    json_object_object_add(projects, alias, json_object_new_string(directory));
    g_autofree char *registry_contents = g_strconcat(
        json_object_to_json_string_ext(projects, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE),
        "\n", NULL);

    g_autofree char *config = join(directory, "swatch.json");
    g_autoptr(GError) error = NULL;
    g_autofree char *contents = custom_config ? g_strconcat(
        json_object_to_json_string_ext(custom_config, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE),
        "\n", NULL) : project_template(alias);

    // Публикуем готовый конфиг целиком и только на свободное имя.
    g_autofree char *staging = join(directory, STAGING_PREFIX "XXXXXX");
    if (!mkdtemp(staging)) {
        perror(directory);
        return EXIT_FAILURE;
    }
    g_autofree char *staged = join(staging, "swatch.json");
    int result = EXIT_FAILURE;
    if (!g_file_set_contents(staged, contents, -1, &error)) {
        fprintf(stderr, "%s\n", error->message);
    } else if (link(staged, config) == -1) {
        if (errno == EEXIST)
            fprintf(stderr, "%s: конфигурация уже существует.\n", config);
        else
            perror(config);
    } else if (!g_file_set_contents_full(registry_target ?: registry, registry_contents, -1,
                                         G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error)) {
        fprintf(stderr, "%s\n", error->message);
        if (unlink(config) == -1)
            perror(config);
    } else {
        printf("Создан %s\nПроект «%s» добавлен в %s\n", config, alias, registry);
        result = EXIT_SUCCESS;
    }
    unlink(staged);
    rmdir(staging);
    return result;
}

static int init_project(const char *alias, const char *path, json_object *custom_config)
{
    if (!alias || !*alias || !g_utf8_validate(alias, -1, NULL))
        fail("Укажи имя проекта в UTF-8. См. --help.");
    g_autofree char *directory = realpath(path, NULL);
    if (!directory || !g_file_test(directory, G_FILE_TEST_IS_DIR)) {
        fprintf(stderr, "%s: каталог проекта не найден или недоступен.\n", path);
        return EXIT_FAILURE;
    }
    g_autofree char *registry = user_projects_path();
    if (!registry)
        fail("Для списка проектов задай HOME или XDG_CONFIG_HOME.");
    g_autofree char *config_dir = parent(registry);
    if (g_mkdir_with_parents(config_dir, 0700) == -1) {
        perror(config_dir);
        return EXIT_FAILURE;
    }
    int lock = open(config_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (lock < 0 || flock(lock, LOCK_EX) == -1) {
        perror(config_dir);
        if (lock >= 0)
            close(lock);
        return EXIT_FAILURE;
    }
    int result = init_project_locked(alias, directory, registry, custom_config);
    close(lock);
    return result;
}

static int run_command(char *const argv[], const posix_spawn_file_actions_t *actions)
{
    if (stopped)
        return -1;
    extern char **environ;
    pid_t child;
    int error = posix_spawnp(&child, argv[0], actions, NULL, argv, environ);
    if (error) {
        fprintf(stderr, "%s: %s\n", argv[0], strerror(error));
        return 127;
    }
    int status;
    for (;;) {
        if (stopped)
            kill(child, SIGTERM);
        if (waitpid(child, &status, 0) == child)
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (errno != EINTR) {
            perror("waitpid");
            return -1;
        }
    }
}

static int run(char *const argv[])
{
    return run_command(argv, NULL);
}

static int run_with_diagnostics(char *const argv[], bool *warnings)
{
    if (!warnings)
        return run(argv);

    FILE *capture = tmpfile();
    if (!capture)
        return run(argv);
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    int result;
    if (error) {
        result = run(argv);
    } else {
        int capture_fd = fileno(capture);
        error = posix_spawn_file_actions_adddup2(&actions, capture_fd, STDERR_FILENO);
        if (!error && capture_fd != STDERR_FILENO)
            error = posix_spawn_file_actions_addclose(&actions, capture_fd);
        result = error ? run(argv) : run_command(argv, &actions);
        posix_spawn_file_actions_destroy(&actions);
    }
    rewind(capture);
    char buffer[4096];
    size_t size;
    while ((size = fread(buffer, 1, sizeof buffer, capture)) != 0) {
        *warnings = true;
        fwrite(buffer, 1, size, stderr);
    }
    fclose(capture);
    return result;
}

enum swatch_action { FOREGROUND, START, STATUS, STOP, RESTART, LOGS, INIT, SETTINGS, NEW_PROJECT, CHECK_CONFIG, RESTART_RUNNING, RUN_TASK };

enum cli_option {
    OPT_UNKNOWN, OPT_INIT, OPT_START, OPT_STATUS, OPT_STOP, OPT_RESTART, OPT_LOGS,
    OPT_ONCE, OPT_CONFIG, OPT_SETTINGS, OPT_NEW_PROJECT, OPT_CHECK_CONFIG, OPT_RESTART_RUNNING, OPT_VERSION, OPT_HELP, OPT_TASK, OPT_END
};

static const struct {
    const char *short_name, *long_name, *arguments, *description;
    enum swatch_action action;
} cli_options[] = {
    [OPT_INIT] = {"-i", "--init", "ПРОЕКТ [КАТАЛОГ]", "Создать swatch.json и добавить проект в projects.json.", INIT},
    [OPT_START] = {"-s", "--start", NULL, "Запустить проект в фоне через systemd --user.", START},
    [OPT_STATUS] = {"-t", "--status", NULL, "Показать состояние фонового проекта.", STATUS},
    [OPT_STOP] = {"-x", "--stop", NULL, "Остановить фоновый проект и закрыть трей.", STOP},
    [OPT_RESTART] = {"-r", "--restart", NULL, "Перезапустить фоновый проект или запустить остановленный.", RESTART},
    [OPT_LOGS] = {"-l", "--logs", NULL, "Показать последние 50 строк журнала фонового проекта.", LOGS},
    [OPT_ONCE] = {"-o", "--once", NULL, "Собрать CSS, JavaScript и изображения один раз и завершить работу."},
    [OPT_CONFIG] = {"-c", "--config", "ПУТЬ", "Использовать конфиг по указанному пути."},
    [OPT_SETTINGS] = {NULL, "--settings", NULL, "Открыть форму настроек проекта.", SETTINGS},
    [OPT_NEW_PROJECT] = {NULL, "--new-project", NULL, "Открыть мастер создания проекта.", NEW_PROJECT},
    [OPT_CHECK_CONFIG] = {NULL, "--check-config", NULL, "Проверить настройки проекта.", CHECK_CONFIG},
    [OPT_RESTART_RUNNING] = {NULL, "--restart-running", NULL, "Перезапустить работающий фоновый проект.", RESTART_RUNNING},
    [OPT_VERSION] = {"-v", "--version", NULL, "Показать версию Swatch."},
    [OPT_HELP] = {"-h", "--help", NULL, "Показать эту справку."},
    [OPT_TASK] = {NULL, "--task", "ИМЯ", "Запустить пользовательскую задачу сборки.", RUN_TASK},
    [OPT_END] = {NULL, "--", NULL, "Считать следующие аргументы позиционными."}
};

static enum cli_option option_for(const char *argument)
{
    for (size_t i = OPT_INIT; i < G_N_ELEMENTS(cli_options); i++)
        if (!strcmp(argument, cli_options[i].long_name) ||
            !g_strcmp0(argument, cli_options[i].short_name))
            return (enum cli_option)i;
    return OPT_UNKNOWN;
}

static int start_service(char *unit, const char *config, const char *project, const char *alias,
                         const char *compiler)
{
    const char *const inherited[] = {
        "PATH", "LANG", "LC_ALL", "LC_CTYPE", "LC_MESSAGES", "DISPLAY", "WAYLAND_DISPLAY",
        "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS", "XDG_RUNTIME_DIR", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME",
        "XDG_CURRENT_DESKTOP", "XDG_SESSION_TYPE", "GTK_THEME", "SWATCH_SASS"
    };
    char *executable = realpath("/proc/self/exe", NULL);
    if (!executable) {
        perror("/proc/self/exe");
        return EXIT_FAILURE;
    }
    char *unit_option = g_strdup_printf("--unit=%s", unit);
    char *service_unit = g_strdup_printf("--setenv=SWATCH_SERVICE_UNIT=%s", unit);
    char *description = g_strdup_printf("--description=Swatch — %s", project);
    char *directory = parent(config);
    char *working_directory = g_strdup_printf("--working-directory=%s", directory);
    free(directory);

    char *initial[] = {
        "systemd-run", "--user", "--collect", "--service-type=exec", "--expand-environment=no",
        unit_option, description, working_directory, service_unit
    };
    char *args[G_N_ELEMENTS(initial) + G_N_ELEMENTS(inherited) + 6];
    memcpy(args, initial, sizeof initial);
    size_t count = G_N_ELEMENTS(initial);
    char *environment[G_N_ELEMENTS(inherited)];
    size_t environment_size = 0;
    for (size_t i = 0; i < G_N_ELEMENTS(inherited); i++) {
        const char *value = getenv(inherited[i]);
        if (value) {
            if (strcmp(inherited[i], "SWATCH_SASS") == 0 && compiler)
                value = compiler;
            environment[environment_size] = g_strdup_printf("--setenv=%s=%s", inherited[i], value);
            args[count++] = environment[environment_size++];
        }
    }
    char *project_alias = alias ? g_strdup_printf("--setenv=SWATCH_SERVICE_PROJECT=%s", alias) : NULL;
    if (project_alias)
        args[count++] = project_alias;
    args[count++] = "--";
    args[count++] = executable;
    args[count++] = "--config";
    args[count++] = (char *)config;
    args[count] = NULL;

    int result = run(args);
    for (size_t i = 0; i < environment_size; i++)
        g_free(environment[i]);
    g_free(project_alias);
    g_free(working_directory);
    g_free(description);
    g_free(unit_option);
    g_free(service_unit);
    free(executable);
    return result;
}

static char *project_unit(const char *config)
{
    g_autofree char *checksum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, config, -1);
    return g_strdup_printf("swatch-%.32s.service", checksum);
}

static void show_service_project(char *unit, const char *project)
{
    char *args[] = {"systemctl", "--user", "show", "--property=MainPID", "--value", "--", unit, NULL};
    g_autofree char *output = NULL;
    int status;
    if (g_spawn_sync(NULL, args, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                     NULL, NULL, &output, NULL, &status, NULL) &&
        g_spawn_check_wait_status(status, NULL)) {
        char *end = NULL;
        unsigned long long pid = g_ascii_strtoull(output, &end, 10);
        if (pid > 0 && end > output && *g_strstrip(end) == '\0') {
            printf("Проект: %s (PID %llu)\n", project, pid);
            return;
        }
    }
    printf("Проект: %s\n", project);
}

static int background(enum swatch_action action, const char *config, const char *project,
                      const char *alias, const char *compiler)
{
    g_autofree char *unit = project_unit(config);
    int result;
    if (action == STATUS) {
        result = run((char *[]){"systemctl", "--user", "--no-pager", "status", "--", unit, NULL});
    } else if (action == LOGS) {
        result = run((char *[]){"journalctl", "--user", "--no-pager", "-n", "50", "-u", unit, NULL});
        g_autofree char *file = history_path(unit);
        if (g_file_test(file, G_FILE_TEST_IS_REGULAR))
            result = run((char *[]){"tail", "-n", "50", "--", file, NULL});
    } else {
        // systemctl is-active distinguishes a loaded inactive unit (3) from an absent unit (4).
        int state = run((char *[]){"systemctl", "--user", "is-active", "--quiet", "--", unit, NULL});
        if (action == RESTART_RUNNING) {
            if (state != 0) {
                fputs("Фоновый проект Swatch не запущен или недоступен. Если он запущен в терминале, открой настройки из трея.\n", stderr);
                return EXIT_FAILURE;
            }
            result = run((char *[]){ "systemctl", "--user", "try-restart", "--", unit, NULL });
        } else if (state != 0 && state != 3 && state != 4) {
            result = state;
        } else if ((action == START && state == 0) || (action == STOP && state == 4)) {
            printf(action == START ? "Swatch уже запущен (%s).\n" : "Swatch уже остановлен (%s).\n", config);
            result = EXIT_SUCCESS;
        } else if (state == 4) {
            result = start_service(unit, config, project, alias, compiler);
        } else {
            char *command = action == STOP ? "stop" : action == RESTART ? "restart" : "start";
            result = run((char *[]){"systemctl", "--user", command, "--", unit, NULL});
        }
    }
    if (!result && (action == START || action == RESTART))
        show_service_project(unit, project);
    return result < 0 ? EXIT_FAILURE : result;
}

static int copy_contents(int input, int output)
{
    char buffer[65536];
    off_t length = 0;
    ssize_t count;
    while ((count = read(input, buffer, sizeof buffer)) > 0) {
        for (ssize_t offset = 0; offset < count;) {
            ssize_t written = write(output, buffer + offset, (size_t)(count - offset));
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0) {
                if (written == 0)
                    errno = EIO;
                return -1;
            }
            offset += written;
        }
        length += count;
    }
    return count == 0 ? ftruncate(output, length) : -1;
}

static int replace_contents(const char *staged, const char *path, const struct stat *expected)
{
    int source = open(staged, O_RDONLY | O_CLOEXEC);
    if (source < 0)
        return -1;
    int destination = open(path, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    int result = -1;
    if (destination >= 0) {
        struct stat actual;
        if (fstat(destination, &actual) == 0) {
            if (!S_ISREG(actual.st_mode) || actual.st_dev != expected->st_dev ||
                actual.st_ino != expected->st_ino)
                errno = ESTALE;
            else
                result = copy_contents(source, destination);
        }
        int saved = errno;
        if (close(destination) < 0 && result == 0)
            result = -1;
        else
            errno = saved;
    }
    int saved = errno;
    close(source);
    errno = saved;
    return result;
}

static int publish(const char *staged, const char *path)
{
    struct stat existing, generated;
    if (lstat(path, &existing) == -1)
        return errno == ENOENT ? rename(staged, path) : -1;
    if (!S_ISREG(existing.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    if (stat(staged, &generated) == -1)
        return -1;
    if (existing.st_uid != generated.st_uid || existing.st_gid != generated.st_gid)
        return replace_contents(staged, path, &existing);
    if (chmod(staged, existing.st_mode & 0777) == -1)
        return -1;
    return rename(staged, path);
}

/* Staging one directory down adds one ../ to Sass's relative source URLs. */
static bool relocate_map(const char *path, json_object *map, bool processed)
{
    json_object *sources = member(map, "sources");
    bool valid = json_object_is_type(sources, json_type_array);
    if (valid) {
        // Sass leaves sources out of the map. Empty placeholders would hide the real files in DevTools.
        if (processed)
            json_object_object_del(map, "sourcesContent");
        for (size_t i = 0; i < json_object_array_length(sources); i++) {
            const char *source = json_object_get_string(json_object_array_get_idx(sources, i));
            if (source && strncmp(source, "../", 3) == 0)
                json_object_array_put_idx(sources, i, json_object_new_string(source + 3));
        }
        valid = json_object_to_file_ext(path, map, JSON_C_TO_STRING_PLAIN) == 0;
    }
    return valid;
}

static const char *css_processor(json_object *config)
{
    const char *selected = string(config, "cssProcessor");
    if (selected)
        return selected;
    if (enabled(config, "lightningCss"))
        return "lightning";
    return enabled(config, "autoprefixer") ? "autoprefixer" : "none";
}

static bool run_autoprefixer(json_object *config, char *css, char *map, bool *warnings)
{
    g_autofree char *script = bundled_path("autoprefixer/runner.cjs");
    if (!script || access(script, R_OK) != 0) {
        fputs("Autoprefixer: сценарий обработки не найден. Обнови установку Swatch.\n", stderr);
        return false;
    }
    const char *options = json_object_to_json_string_ext(member(config, "autoprefixer"), JSON_C_TO_STRING_PLAIN);
    g_autofree char *node = bundled_path("autoprefixer/node");
    char *args[] = {node && access(node, X_OK) == 0 ? node : "node", script,
                    css ? "transform" : "check", (char *)options, css, map, NULL};
    return run_with_diagnostics(args, warnings) == 0;
}

static bool compile(json_object *config, const char *input, const char *output, bool *warnings)
{
    char *directory = parent(output);
    char *staging = join(directory, STAGING_PREFIX "XXXXXX");
    if (!mkdirs(directory) || !mkdtemp(staging)) {
        perror(output);
        free(staging);
        free(directory);
        return false;
    }
    free(directory);
    const char *slash = strrchr(output, '/');
    char *staged = join(staging, slash ? slash + 1 : output);
    char *staged_map, *output_map;
    if (asprintf(&staged_map, "%s.map", staged) < 0 || asprintf(&output_map, "%s.map", output) < 0)
        fail("Недостаточно памяти.");

    const char *style = string(config, "style");
    bool compressed = style && strcmp(style, "compressed") == 0;
    bool source_map = json_object_get_boolean(member(config, "sourceMap"));
    json_object *silenced = member(config, "silenceDeprecations");
    size_t count = silenced ? json_object_array_length(silenced) : 0;
    char **args = calloc(count + 8, sizeof *args);
    if (!args)
        fail("Недостаточно памяти.");
    size_t argc = 0;
    args[argc++] = (char *)sass;
    args[argc++] = "--no-error-css";
    args[argc++] = source_map ? "--source-map" : "--no-source-map";
    args[argc++] = compressed ? "--style=compressed" : "--style=expanded";
    for (size_t i = 0; i < count; i++) {
        const char *warning = json_object_get_string(json_object_array_get_idx(silenced, i));
        if (asprintf(&args[argc++], "--silence-deprecation=%s", warning) < 0)
            fail("Недостаточно памяти.");
    }
    args[argc++] = "--";
    args[argc++] = (char *)input;
    args[argc] = staged;
    bool ok = run_with_diagnostics(args, warnings) == 0 && !stopped;
    for (size_t i = 0; i < count; i++)
        free(args[4 + i]);
    free(args);

    const char *processor = css_processor(config);
    bool processed = strcmp(processor, "lightning") == 0;
    if (ok && processed)
        ok = lightning_transform(staged, source_map ? staged_map : NULL, compressed);
    if (ok && strcmp(processor, "autoprefixer") == 0)
        ok = run_autoprefixer(config, staged, source_map ? staged_map : NULL, warnings);
    g_autoptr(json_object) map = ok && source_map ? json_object_from_file(staged_map) : NULL;
    const char *indent = string(config, "cssIndent");
    bool tabs = indent && strcmp(indent, "tabs") == 0;
    json_object *width = member(config, tabs ? "cssIndentTabs" : "cssIndentWidth");
    unsigned indent_width = width ? (unsigned)json_object_get_int(width) : (tabs ? 1 : 2);
    if (ok && !compressed && (!source_map || map)
        && !css_format(staged, map, indent, indent_width)) {
        fprintf(stderr, "%s: не удалось изменить отступы CSS.\n", output);
        ok = false;
    }
    if (ok && source_map && !relocate_map(staged_map, map, processed)) {
        fprintf(stderr, "%s: не удалось подготовить карту исходников.\n", output_map);
        ok = false;
    }
    if (ok && ((source_map && publish(staged_map, output_map) == -1) || publish(staged, output) == -1)) {
        perror(output);
        ok = false;
    }
    unlink(staged_map);
    unlink(staged);
    rmdir(staging);
    free(output_map);
    free(staged_map);
    free(staged);
    free(staging);
    return ok;
}

enum notification_kind { NOTICE_FILES, NOTICE_SCSS, NOTICE_ERROR };

static void notify_project(json_object *config, const char *project, const char *message, enum notification_kind kind)
{
    const bool error = kind == NOTICE_ERROR;
    json_object *flag = member(config, error ? "errorNotifications" : "notifications");
    if (kind == NOTICE_SCSS && member(config, "scssNotifications"))
        flag = member(config, "scssNotifications");
    if (!(flag ? json_object_get_boolean(flag) : error) ||
        !(getenv("DBUS_SESSION_BUS_ADDRESS") || getenv("XDG_RUNTIME_DIR")))
        return;

    g_autofree char *valid_name = g_utf8_make_valid(project, -1);
    g_autofree char *upper_name = g_utf8_strup(valid_name, -1);
    g_autofree char *title = g_strdup_printf("Проект: %s", upper_name);
    g_autofree char *valid = g_utf8_make_valid(message, -1);
    g_autofree char *body = g_markup_escape_text(valid, -1);
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    const struct breeze_palette palette = breeze_desktop_palette(bus);
    g_autofree char *path = bundled_path(error ? "icons/breeze/22/data-error.svg" : "icons/breeze/22/data-success.svg");
    g_autofree char *artwork = breeze_notification_uri(path, &palette);
    char *icon = artwork ?: (error ? "dialog-error" : "emblem-default");
    char *args[] = {"notify-send", "--app-name=Swatch", "--icon", icon, "--", title, body, NULL};
    run(args);
}

static bool build(json_object *config, const char *project, bool *warnings, bool changed)
{
    bool success = true;
    if (!json_object_object_length(member(config, "targets")))
        return !stopped;
    puts("Сборка SCSS…");
    json_object_object_foreach(member(config, "targets"), input, value) {
        if (stopped)
            break;
        const char *output = json_object_get_string(value);
        bool ok = compile(config, input, output, warnings);
        success = success && ok;
        if (ok)
            printf("CSS обновлён: %s\n", output);
        else if (!stopped)
            fprintf(stderr, "Ошибка сборки: %s\n", input);
        if (!stopped && (!ok || changed)) {
            g_autofree char *message = g_strdup_printf("%s\n%s",
                ok ? "CSS обновлён" : "Ошибка сборки SCSS", ok ? output : input);
            notify_project(config, project, message, ok ? NOTICE_SCSS : NOTICE_ERROR);
        }
    }
    return success && !stopped;
}

static long long milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1)
        fail("Не удалось прочитать монотонные часы.");
    return now.tv_sec * 1000LL + now.tv_nsec / 1000000;
}

struct live_settings {
    const struct build_tasks *tasks;
    char *root, *proxy;
    bool static_site;
    enum css_mode css_mode;
    GHashTable *routes;
    char **ignored, **outputs;
    size_t ignored_count, output_count;
    json_object *extensions;
    unsigned port;
    bool lan;
};

struct watcher {
    bool directory_changed;
    int fd;
    char **paths;
    size_t capacity;
};

static char *absolute_path(const char *base, const char *input)
{
    char *path = input[0] == '/' ? strdup(input) : join(base, input);
    if (!path)
        fail("Недостаточно памяти.");
    char *result = malloc(strlen(path) + 2);
    if (!result)
        fail("Недостаточно памяти.");
    size_t length = 0;
    char *state;
    for (char *part = strtok_r(path, "/", &state); part; part = strtok_r(NULL, "/", &state)) {
        if (!strcmp(part, "..")) {
            while (length && result[--length] != '/')
                ;
        } else if (strcmp(part, ".")) {
            result[length++] = '/';
            size_t size = strlen(part);
            memcpy(result + length, part, size);
            length += size;
        }
    }
    if (!length)
        result[length++] = '/';
    result[length] = '\0';
    free(path);
    return result;
}

static bool under(const char *path, const char *directory)
{
    size_t length = strlen(directory);
    return !strncmp(path, directory, length) &&
           (length == 1 || path[length] == '\0' || path[length] == '/');
}

static char *proxy_address(const char *input, const char *name)
{
    if (!input)
        fail("Укажи liveReload.proxy.");
    const char tag[] = "{name}";
    char *address = strdup(input);
    if (!address)
        fail("Недостаточно памяти.");
    for (char *tag_at; (tag_at = strstr(address, tag));) {
        if (!*name || strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.") != strlen(name))
            fail("Имя проекта для {name} должно быть именем хоста.");
        char *expanded;
        if (asprintf(&expanded, "%.*s%s%s", (int)(tag_at - address), address, name,
                     tag_at + sizeof tag - 1) < 0)
            fail("Недостаточно памяти.");
        free(address);
        address = expanded;
    }
    struct evhttp_uri *uri = evhttp_uri_parse(address);
    const char *scheme = uri ? evhttp_uri_get_scheme(uri) : NULL;
    if (!scheme || (strcasecmp(scheme, "http") && strcasecmp(scheme, "https")) ||
        !evhttp_uri_get_host(uri) || !*evhttp_uri_get_host(uri) || evhttp_uri_get_userinfo(uri) ||
        evhttp_uri_get_query(uri) || evhttp_uri_get_fragment(uri) || evhttp_uri_get_port(uri) == 0)
        fail("liveReload.proxy должен содержать адрес HTTP или HTTPS без параметров запроса.");
    evhttp_uri_free(uri);
    size_t length = strlen(address);
    while (length && address[length - 1] == '/')
        address[--length] = '\0';
    return address;
}

static struct live_settings live_settings(json_object *config, const char *base, const char *project)
{
    struct live_settings live = {0};
    json_object *options = member(config, "liveReload");
    if (!options || (json_object_is_type(options, json_type_boolean) && !json_object_get_boolean(options)))
        return live;
    if (!json_object_is_type(options, json_type_object))
        fail("liveReload должен быть объектом или false.");
    const char *route_error = live_routes(options, base, &live.routes, project);
    if (route_error) fail(route_error);
    live.static_site = json_object_object_get_ex(options, "staticRoot", NULL);
    if (live.static_site) {
        const char *site = string(options, "staticRoot");
        if (json_object_object_get_ex(options, "proxy", NULL))
            fail("Выбери либо liveReload.proxy, либо liveReload.staticRoot.");
        live.proxy = site && *site ? realpath(site, NULL) : NULL;
        if (!live.proxy || !g_file_test(live.proxy, G_FILE_TEST_IS_DIR))
            fail("Папка сайта liveReload.staticRoot не найдена.");
    } else {
        live.proxy = proxy_address(string(options, "proxy"), project);
    }
    json_object *port = member(options, "port");
    int64_t number = json_object_get_int64(port);
    if (!json_object_is_type(port, json_type_int) || number < 1 || number > 65535)
        fail("liveReload.port должен быть целым числом от 1 до 65535.");
    live.port = (unsigned)number;
    json_object *lan = NULL;
    if (json_object_object_get_ex(options, "lan", &lan) && !json_object_is_type(lan, json_type_boolean))
        fail("liveReload.lan должен быть true или false.");
    live.lan = json_object_get_boolean(lan);
    const char *mode_error = live_css_mode(options, &live.css_mode);
    if (mode_error) fail(mode_error);
    const char *directory = string(options, "watch");
    live.root = directory && *directory ? realpath(directory, NULL) : NULL;
    struct stat info;
    if (!live.root || stat(live.root, &info) < 0 || !S_ISDIR(info.st_mode))
        fail("Папка liveReload.watch не найдена или недоступна.");
    live.extensions = member(options, "extensions");
    if (!json_object_is_type(live.extensions, json_type_array) || !json_object_array_length(live.extensions))
        fail("Укажи список расширений в liveReload.extensions.");
    for (size_t i = 0; i < json_object_array_length(live.extensions); i++) {
        json_object *entry = json_object_array_get_idx(live.extensions, i);
        const char *suffix = json_object_is_type(entry, json_type_string) ? json_object_get_string(entry) : "";
        if (suffix[0] != '.' || !suffix[1] ||
            strspn(suffix + 1, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != strlen(suffix + 1))
            fail("В liveReload.extensions ожидаются расширения вида .php.");
    }
    json_object *ignore = member(options, "ignore");
    if (ignore && !json_object_is_type(ignore, json_type_array))
        fail("liveReload.ignore должен быть списком путей.");
    live.ignored_count = ignore ? json_object_array_length(ignore) : 0;
    live.ignored = calloc(live.ignored_count + 1, sizeof *live.ignored);
    live.outputs = calloc((size_t)json_object_object_length(member(config, "targets")) + 1, sizeof *live.outputs);
    if (!live.ignored || !live.outputs)
        fail("Недостаточно памяти.");
    for (size_t i = 0; i < live.ignored_count; i++) {
        json_object *entry = json_object_array_get_idx(ignore, i);
        const char *path = json_object_is_type(entry, json_type_string) ? json_object_get_string(entry) : "";
        if (!*path)
            fail("В liveReload.ignore ожидаются непустые пути.");
        live.ignored[i] = absolute_path(base, path);
    }
    json_object_object_foreach(member(config, "targets"), input, output) {
        (void)input;
        live.outputs[live.output_count++] = absolute_path(base, json_object_get_string(output));
    }
    return live;
}

static void free_settings(struct live_settings *live)
{
    for (size_t i = 0; i < live->ignored_count; i++)
        free(live->ignored[i]);
    for (size_t i = 0; i < live->output_count; i++)
        free(live->outputs[i]);
    free(live->ignored);
    free(live->outputs);
    free(live->root);
    g_clear_pointer(&live->routes, g_hash_table_unref);
    free(live->proxy);
}

static bool ignored_path(const struct live_settings *live, const char *path)
{
    for (size_t i = 0; i < live->ignored_count; i++)
        if (under(path, live->ignored[i]))
            return true;
    for (const char *part = path; *part;) {
        part += strspn(part, "/");
        size_t length = strcspn(part, "/");
        if ((length == 4 && !memcmp(part, ".git", 4)) ||
            (length == 12 && !memcmp(part, "node_modules", 12)) ||
            (length >= sizeof STAGING_PREFIX - 1 && !memcmp(part, STAGING_PREFIX, sizeof STAGING_PREFIX - 1)))
            return true;
        part += length;
    }
    return false;
}

static bool tracked(const struct live_settings *live, const char *path)
{
    for (size_t i = 0; i < json_object_array_length(live->extensions); i++)
        if (extension(path, json_object_get_string(json_object_array_get_idx(live->extensions, i))))
            return true;
    return false;
}

static bool generated(const struct live_settings *live, const char *path)
{
    for (size_t i = 0; i < live->output_count; i++)
        if (!strcmp(path, live->outputs[i]))
            return true;
    return false;
}

static bool reload_after_build(const struct live_settings *live)
{
    bool scss = tracked(live, ".scss");
    for (size_t i = 0; i < live->output_count; i++) {
        const char *path = live->outputs[i];
        if (!ignored_path(live, path) && (scss || (under(path, live->root) && tracked(live, path))))
            return true;
    }
    return false;
}

static void watcher_close(struct watcher *watcher)
{
    if (watcher->fd >= 0)
        close(watcher->fd);
    for (size_t i = 0; i < watcher->capacity; i++)
        free(watcher->paths[i]);
    free(watcher->paths);
    *watcher = (struct watcher){.fd = -1};
}

static bool scss_excluded(const GPtrArray *excluded, const char *path)
{
    for (guint i = 0; excluded && i < excluded->len; ++i)
        if (under(path, g_ptr_array_index(excluded, i)))
            return true;
    return false;
}

static GPtrArray *scss_exclusions(json_object *config, const char *base)
{
    GPtrArray *excluded = g_ptr_array_new_with_free_func(free);
    json_object *list = member(config, "scssExclude");
    for (size_t i = 0; list && i < json_object_array_length(list); ++i) {
        const char *input = json_object_get_string(json_object_array_get_idx(list, i));
        char *path = absolute_path(base, input);
        char *resolved = realpath(path, NULL);
        g_ptr_array_add(excluded, path);
        if (resolved)
            g_ptr_array_add(excluded, resolved);
    }
    return excluded;
}

static bool watch_trees(struct watcher *watcher, char *const *paths, const struct live_settings *live, const struct build_tasks *tasks, const GPtrArray *excluded)
{
    watcher_close(watcher);
    watcher->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watcher->fd < 0)
        return false;
    FTS *tree = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    if (!tree)
        return false;
    FTSENT *entry;
    int error = 0;
    while ((errno = 0, entry = fts_read(tree))) {
        if (entry->fts_info == FTS_D && scss_excluded(excluded, entry->fts_path)) {
            fts_set(tree, entry, FTS_SKIP);
            continue;
        }
        if (entry->fts_info == FTS_D && entry->fts_level > 0 &&
            (!strncmp(entry->fts_name, STAGING_PREFIX, sizeof STAGING_PREFIX - 1) ||
             (live && ignored_path(live, entry->fts_path)) ||
             (tasks && (ignored_path(&(struct live_settings){0}, entry->fts_path) ||
                        !build_tasks_watch(tasks, entry->fts_path, TRUE))))) {
            fts_set(tree, entry, FTS_SKIP);
            continue;
        }
        if (entry->fts_info == FTS_DNR || entry->fts_info == FTS_ERR || entry->fts_info == FTS_NS) {
            if (entry->fts_errno == ENOENT && entry->fts_level > 0)
                continue;
            error = entry->fts_errno;
            break;
        }
        if (entry->fts_info != FTS_D)
            continue;
        int id = inotify_add_watch(watcher->fd, entry->fts_accpath, IN_ONLYDIR | IN_CLOSE_WRITE |
                                   IN_CREATE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF);
        if (id < 0) {
            if (errno == ENOENT && entry->fts_level > 0)
                continue;
            error = errno;
            break;
        }
        if ((size_t)id >= watcher->capacity) {
            size_t capacity = (size_t)id * 2 + 32;
            char **expanded = realloc(watcher->paths, capacity * sizeof *expanded);
            if (!expanded)
                fail("Недостаточно памяти.");
            memset(expanded + watcher->capacity, 0, (capacity - watcher->capacity) * sizeof *expanded);
            watcher->paths = expanded;
            watcher->capacity = capacity;
        }
        free(watcher->paths[id]);
        watcher->paths[id] = strdup(entry->fts_path);
        if (!watcher->paths[id])
            fail("Недостаточно памяти.");
    }
    if (!error)
        error = errno;
    fts_close(tree);
    if (error) {
        watcher_close(watcher);
        errno = error;
        return false;
    }
    return true;
}

static bool watch_tree(struct watcher *watcher, char *directory, const struct live_settings *live, const struct build_tasks *tasks)
{
    char *paths[] = {directory, NULL};
    return watch_trees(watcher, paths, live, tasks, NULL);
}

// Canonicalize each root, and keep only the outermost overlapping trees.
// If a source folder is temporarily missing, observe its nearest existing
// ancestor so recreating the folder will refresh the set of watches.
static void add_scss_root(GPtrArray *roots, const char *directory)
{
    g_autofree char *candidate = g_strdup(directory);
    char *resolved = NULL;
    while (true) {
        struct stat info;
        resolved = realpath(candidate, NULL);
        if (resolved && stat(resolved, &info) == 0 && S_ISDIR(info.st_mode))
            break;
        free(resolved);
        resolved = NULL;
        g_autofree char *above = parent(candidate);
        if (!strcmp(above, candidate) || !strcmp(above, "/"))
            return; // Never scan the whole filesystem because of a missing folder.
        g_free(candidate);
        candidate = g_steal_pointer(&above);
    }
    for (guint i = 0; i < roots->len;) {
        const char *other = g_ptr_array_index(roots, i);
        if (under(resolved, other)) {
            free(resolved);
            return;
        }
        if (under(other, resolved))
            g_ptr_array_remove_index(roots, i);
        else
            i++;
    }
    g_ptr_array_add(roots, resolved);
}

static bool watch_scss(struct watcher *watcher, json_object *config, const char *directory, bool initial, const GPtrArray *excluded)
{
    g_autoptr(GPtrArray) roots = g_ptr_array_new_with_free_func(free);
    if (directory)
        add_scss_root(roots, directory);
    json_object_object_foreach(member(config, "targets"), input, output) {
        (void)output;
        g_autofree char *folder = parent(input);
        add_scss_root(roots, folder);
    }
    if (!roots->len) {
        errno = ENOENT;
        return false;
    }
    if (initial)
        for (guint i = 0; i < roots->len; i++)
            printf("Слежу за SCSS в %s\n", (const char *)g_ptr_array_index(roots, i));
    g_ptr_array_add(roots, NULL);
    return watch_trees(watcher, (char *const *)roots->pdata, NULL, NULL, excluded);
}

static bool handle_events(struct watcher *watcher, const struct live_settings *live, bool own_build,
                          bool *refresh, bool *pending, GHashTable *changes, struct build_tasks *tasks, const GPtrArray *excluded)
{
    _Alignas(struct inotify_event) char buffer[65536];
    ssize_t size;
    while ((size = read(watcher->fd, buffer, sizeof buffer)) > 0) {
        for (size_t offset = 0; offset < (size_t)size;) {
            const struct inotify_event *event = (const void *)(buffer + offset);
            offset += sizeof *event + event->len;
            if (event->len && !strncmp(event->name, STAGING_PREFIX, sizeof STAGING_PREFIX - 1))
                continue;
            if (event->mask & (IN_Q_OVERFLOW | IN_DELETE_SELF | IN_MOVE_SELF)) {
                if (event->mask & IN_Q_OVERFLOW)
                    puts("Warning: очередь событий файлов переполнена, часть путей могла быть пропущена.");
                *refresh = *pending = true;
                if (tasks && (event->mask & IN_Q_OVERFLOW))
                    build_tasks_changed(tasks, ".", TRUE);
                continue;
            }
            if (!event->len)
                continue;
            bool directory = (event->mask & IN_ISDIR) != 0;
            if (event->wd < 0 || (size_t)event->wd >= watcher->capacity || !watcher->paths[event->wd])
                continue;
            char *path = join(watcher->paths[event->wd], event->name);
            const bool relevant = (!live || !ignored_path(live, path)) && !scss_excluded(excluded, path);
            const bool changed = event->mask & (IN_CLOSE_WRITE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO);
            const bool scss = extension(path, ".scss");
            if (tasks) {
                if (!ignored_path(&(struct live_settings){0}, path)) {
                    if (directory && build_tasks_watch(tasks, path, TRUE) &&
                        (event->mask & (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO))) {
                        *refresh = true;
                        build_tasks_changed(tasks, path, TRUE);
                    } else if (!directory && (changed || (event->mask & IN_CREATE)))
                        build_tasks_changed(tasks, path, FALSE);
                }
            } else if (relevant && directory && (event->mask & (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO))) {
                *refresh = *pending = true;
            } else if (relevant && !directory && changed &&
                       (!live ? scss : !scss && tracked(live, path) && !(own_build && generated(live, path)) &&
                        !build_tasks_javascript_input(live->tasks, path))) {
                g_hash_table_add(changes, g_steal_pointer(&path));
                *pending = true;
            }
            free(path);
        }
    }
    return size < 0 && (errno == EAGAIN || errno == EINTR);
}

static bool process_events(struct watcher *watcher, char *root, const struct live_settings *live,
                           bool own_build, long long *deadline, GHashTable *changes, json_object *scss_config, const GPtrArray *excluded)
{
    bool refresh = false, pending = false;
    if (!handle_events(watcher, live, own_build, &refresh, &pending, changes, NULL, excluded) ||
        (refresh && !(scss_config ? watch_scss(watcher, scss_config, root, false, excluded)
                                 : watch_tree(watcher, root, live, NULL)))) {
        fprintf(stderr, "Error: Ошибка наблюдения за %s: %s\n", scss_config ? "SCSS" : root, strerror(errno));
        return false;
    }
    if (refresh) watcher->directory_changed = true;
    if (pending)
        *deadline = milliseconds() + 180;
    return true;
}

static enum reload_kind page_event(const struct live_settings *live, GHashTable *changes)
{
    if (!g_hash_table_size(changes)) return RELOAD_PAGE;
    GHashTableIter iter;
    gpointer path;
    g_hash_table_iter_init(&iter, changes);
    while (g_hash_table_iter_next(&iter, &path, NULL))
        if (!extension(path, ".css")) return RELOAD_PAGE;
    return live_css_event(live->css_mode, false);
}

static void log_file_changes(GHashTable *paths, const char *status, const char *operation)
{
    GList *sorted = g_list_sort(g_hash_table_get_keys(paths), (GCompareFunc)g_strcmp0);
    for (const GList *entry = sorted; entry; entry = entry->next) {
        g_autofree char *path = g_utf8_make_valid(entry->data, -1);
        printf("%s: %s — %s\n", status, operation, g_strdelimit(path, "\r\n\t", '?'));
    }
    g_list_free(sorted);
    g_hash_table_remove_all(paths);
}

static void task_log(const char *message, void *data)
{
    (void)data;
    puts(message);
}

static gboolean task_cancelled(void)
{
    return stopped != 0;
}

static bool watch(json_object *config, char *directory, const char *project, struct live_settings *live,
                  struct tray *tray, enum tray_action *action, char *base, struct build_tasks *tasks)
{
    struct watcher scss = {.fd = -1}, pages = {.fd = -1}, task_files = {.fd = -1};
    g_autoptr(GHashTable) scss_changes = g_hash_table_new_full(g_str_hash, g_str_equal, free, NULL);
    g_autoptr(GHashTable) page_changes = g_hash_table_new_full(g_str_hash, g_str_equal, free, NULL);
    g_autoptr(GPtrArray) excluded = scss_exclusions(config, base);
    const bool watches_scss = json_object_object_length(member(config, "targets")) != 0;
    if (watches_scss && !watch_scss(&scss, config, directory, true, excluded)) {
        perror("SCSS");
        notify_project(config, project, "Ошибка запуска наблюдения за SCSS. Подробности в журнале.", NOTICE_ERROR);
        watcher_close(&scss);
        return false;
    }
    if (build_tasks_watch(tasks, base, TRUE) && !watch_tree(&task_files, base, NULL, tasks)) {
        fprintf(stderr, "Error: Не удалось запустить наблюдение за задачами: %s\n", strerror(errno));
        watcher_close(&task_files);
    }
    struct live_server *server = NULL;
    if (live->proxy && watch_tree(&pages, live->root, live, NULL))
        server = live_start(live->proxy, live->port, live->lan, live->static_site, live->routes);
    if (server) {
        printf("Live reload: http://localhost:%u → %s\n", live->port, live->proxy);
        if (live->lan && !live_lan_available(server))
            fprintf(stderr, "Error: LAN-предпросмотр недоступен. Проверь локальный IPv4-адрес и порт.\n");
    } else if (live->proxy) {
        const char *message = "Live Reload не запущен. Проверь папку наблюдения и порт.";
        fprintf(stderr, "Error: %s\n", message);
        notify_project(config, project, message, NOTICE_ERROR);
        watcher_close(&pages);
    }
    tray_update(tray, true, server != NULL);
    build_tasks_migrate_images(tasks, task_log, NULL);
    build_tasks_schedule_builtin(tasks);
    bool reload_css = watches_scss && server && reload_after_build(live);
    const char *php_log = string(config, "phpErrorLog");
    struct php_log_watch php_watch;
    php_log_watch_start(&php_watch, php_log);
    long long diagnostics_at = milliseconds() + 400;
    bool ready_css = build(config, project, NULL, false);
    bool ok = true;
    long long scss_at = 0, pages_at = 0;
    if (server && !process_events(&pages, live->root, live, true, &pages_at, page_changes, NULL, NULL))
        ok = false;
    if (ok && reload_css && ready_css && !pages_at)
        live_notify(server, live_css_event(live->css_mode, true));
    while (ok && !stopped) {
        build_tasks_tick(tasks, task_log, NULL);
        long long next = scss_at && (!pages_at || scss_at < pages_at) ? scss_at : pages_at;
        if ((server || (php_log && *php_log)) && (!next || diagnostics_at < next))
            next = diagnostics_at;
        if (build_tasks_pending(tasks)) {
            const long long task_poll = milliseconds() + 40;
            if (!next || task_poll < next)
                next = task_poll;
        }
        long long remaining = next ? next - milliseconds() : -1;
        struct pollfd descriptors[] = {
            {.fd = scss.fd, .events = POLLIN},
            {.fd = pages.fd, .events = POLLIN},
            {.fd = tray_fd(tray), .events = POLLIN},
            {.fd = termination_fd, .events = POLLIN},
            {.fd = task_files.fd, .events = POLLIN}
        };
        int ready = poll(descriptors, sizeof descriptors / sizeof descriptors[0],
                         next ? (remaining > 0 ? (int)remaining : 0) : -1);
        if (stopped || (descriptors[3].revents & POLLIN))
            break;
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0 || ((descriptors[0].revents | descriptors[1].revents) & (POLLERR | POLLHUP | POLLNVAL))) {
            fprintf(stderr, "Ошибка наблюдения за файлами.\n");
            ok = false;
            break;
        }
        if (descriptors[2].revents & POLLIN) {
            *action = tray_read(tray);
            if (*action == TRAY_STOP || *action == TRAY_RESTART || *action == TRAY_EXIT || *action == TRAY_APPLY_SETTINGS || *action == TRAY_SWITCH)
                break;
        }
        if ((descriptors[0].revents & POLLIN) && !process_events(&scss, directory, NULL, false, &scss_at, scss_changes, config, excluded)) {
            ok = false;
            break;
        }
        if ((descriptors[1].revents & POLLIN) && !process_events(&pages, live->root, live, false, &pages_at, page_changes, NULL, NULL)) {
            ok = false;
            break;
        }
        if (descriptors[4].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) {
            bool refresh = false, pending = false;
            if (!handle_events(&task_files, NULL, false, &refresh, &pending, NULL, tasks, NULL) ||
                (refresh && !watch_tree(&task_files, base, NULL, tasks))) {
                fprintf(stderr, "Error: Наблюдение за задачами остановлено: %s\n", strerror(errno));
                watcher_close(&task_files);
            }
        }
        bool css_ready = false;
        long long now = milliseconds();
        if (now >= diagnostics_at) {
            char latest[2048];
            unsigned count = php_log_watch_poll(&php_watch, php_log, latest, sizeof latest);
            if (count) {
                g_autofree char *message = count == 1 ? g_strdup_printf("Ошибка PHP / веб-сервера\n%.250s", latest) :
                    g_strdup_printf("Ошибок PHP / веб-сервера: %u. Подробности в журнале.", count);
                notify_project(config, project, message, NOTICE_ERROR);
            }
            g_autofree char *error = live_take_error(server);
            if (error) {
                fprintf(stderr, "Error: Live Reload: %s\n", error);
                if (!count)
                    notify_project(config, project, error, NOTICE_ERROR);
            }
            diagnostics_at = now + 400;
        }
        if (scss_at && now >= scss_at && !stopped) {
            scss_at = 0;
            bool warnings = false;
            ready_css = build(config, project, &warnings, g_hash_table_size(scss_changes) > 0);
            if (!stopped)
                log_file_changes(scss_changes, !ready_css ? "Error" : warnings ? "Warning" : "Ok", "Сборка SCSS");
            if (server && !process_events(&pages, live->root, live, true, &pages_at, page_changes, NULL, NULL)) {
                ok = false;
                break;
            }
            css_ready = reload_css && ready_css;
        }
        if (css_ready || (pages_at && now >= pages_at && (!scss_at || !reload_css))) {
            enum reload_kind kind = pages_at ? page_event(live, page_changes)
                                             : live_css_event(live->css_mode, true);
            if (pages.directory_changed) kind = RELOAD_PAGE;
            pages.directory_changed = false;
            pages_at = 0;
            puts(kind == RELOAD_CSS ? "Live reload: обновление стилей."
                                   : "Live reload: обновление страницы.");
            if (g_hash_table_size(page_changes))
                notify_project(config, project, kind == RELOAD_CSS ? "Live Reload обновил стили."
                                                                   : "Live Reload обновил страницу.", NOTICE_FILES);
            log_file_changes(page_changes, "Ok", "Live reload");
            live_notify(server, kind);
        } else if (pages_at && scss_at && reload_css && pages_at < scss_at) {
            pages_at = scss_at;
        }
    }
    if (!ok && !stopped)
        notify_project(config, project, "Ошибка наблюдения за файлами. Подробности в журнале.", NOTICE_ERROR);
    live_stop(server);
    watcher_close(&scss);
    watcher_close(&pages);
    watcher_close(&task_files);
    build_tasks_stop(tasks);
    return ok;
}

static void validate(json_object *config)
{
    const char *project_root = string(config, "projectRoot");
    if (member(config, "projectRoot") && (!project_root || !*project_root))
        fail("projectRoot должен содержать путь к основной папке проекта.");
    if (member(config, "description") && !string(config, "description"))
        fail("description должен быть строкой.");
    const char *style = string(config, "style");
    if (member(config, "style") && (!style || (strcmp(style, "compressed") && strcmp(style, "expanded"))))
        fail("style должен быть expanded или compressed.");
    const char *processor = string(config, "cssProcessor");
    if (member(config, "cssProcessor") && (!processor ||
        (strcmp(processor, "none") && strcmp(processor, "lightning") && strcmp(processor, "autoprefixer"))))
        fail("cssProcessor должен быть none, lightning или autoprefixer.");
    const char *indent = string(config, "cssIndent");
    if (member(config, "cssIndent") && (!indent ||
        (strcmp(indent, "native") && strcmp(indent, "spaces") && strcmp(indent, "tabs"))))
        fail("cssIndent должен быть native, spaces или tabs.");
    const char *width_options[] = {"cssIndentWidth", "cssIndentTabs"};
    for (size_t i = 0; i < G_N_ELEMENTS(width_options); i++) {
        json_object *width = member(config, width_options[i]);
        if (width && (!json_object_is_type(width, json_type_int) ||
            json_object_get_int64(width) < 1 || json_object_get_int64(width) > 8)) {
            fprintf(stderr, "%s должен быть целым числом от 1 до 8.\n", width_options[i]);
            exit(EXIT_FAILURE);
        }
    }
    const char *flags[] = {"notifications", "scssNotifications", "errorNotifications", "sourceMap", "tray"};
    for (size_t i = 0; i < sizeof flags / sizeof flags[0]; i++) {
        json_object *flag = member(config, flags[i]);
        if (flag && !json_object_is_type(flag, json_type_boolean)) {
            fprintf(stderr, "%s должен быть true или false.\n", flags[i]);
            exit(EXIT_FAILURE);
        }
    }
    json_object *silenced = member(config, "silenceDeprecations");
    if (silenced) {
        if (!json_object_is_type(silenced, json_type_array))
            fail("silenceDeprecations должен быть массивом строк.");
        for (size_t i = 0; i < json_object_array_length(silenced); i++) {
            if (!json_object_is_type(json_object_array_get_idx(silenced, i), json_type_string))
                fail("silenceDeprecations должен быть массивом строк.");
        }
    }
    const bool builtin = member(config, "javascript") || member(config, "images") ||
                         json_object_is_type(member(config, "disabledImages"), json_type_object);
    json_object *reload = member(config, "liveReload");
    json_object *routes = member(reload, "staticRoutes");
    json_object *proxyRoutes = member(reload, "proxyRoutes");
    const bool static_site = member(reload, "staticRoot") ||
        (json_object_is_type(routes, json_type_object) && json_object_object_length(routes)) ||
        (json_object_is_type(proxyRoutes, json_type_object) && json_object_object_length(proxyRoutes));
    json_object *targets = NULL;
    if (!json_object_object_get_ex(config, "targets", &targets) && (builtin || static_site)) {
        targets = json_object_new_object();
        json_object_object_add(config, "targets", targets);
    }
    if (!json_object_is_type(targets, json_type_object) ||
        (!json_object_object_length(targets) && !builtin && !static_site))
        fail("Настрой сборку SCSS, JavaScript, изображения или встроенный HTTP-сервер.");
    json_object_object_foreach(targets, input, output) {
        if (!extension(input, ".scss") || !json_object_is_type(output, json_type_string) ||
            !extension(json_object_get_string(output), ".css"))
            fail("В targets ожидаются пути .scss → .css.");
    }
    if (member(config, "watch") && !string(config, "watch"))
        fail("watch должен содержать путь к дополнительной папке SCSS.");
    json_object *excluded = member(config, "scssExclude");
    if (json_object_object_get_ex(config, "scssExclude", &excluded)) {
        if (!json_object_is_type(excluded, json_type_array))
            fail("scssExclude должен быть списком папок.");
        for (size_t i = 0; i < json_object_array_length(excluded); ++i) {
            json_object *item = json_object_array_get_idx(excluded, i);
            if (!json_object_is_type(item, json_type_string) || !json_object_get_string_len(item) ||
                strlen(json_object_get_string(item)) != (size_t)json_object_get_string_len(item))
                fail("scssExclude должен содержать непустые пути к папкам.");
        }
    }
}

static char *bundled_sass(void)
{
    const char *override = getenv("SWATCH_SASS");
    if (override && *override) {
        char *path = strchr(override, '/') ? realpath(override, NULL) : strdup(override);
        if (!path || (strchr(path, '/') && access(path, X_OK) != 0))
            fail("SWATCH_SASS должен указывать на исполняемый Dart Sass.");
        return path;
    }
    char *path = bundled_path("dart-sass/sass");
    if (path && access(path, X_OK) == 0)
        return path;
    free(path);
    return NULL;
}

static void show_help(void)
{
    puts("Swatch " SWATCH_VERSION " — наблюдение за сайтом, сборка SCSS в CSS на лету, по мере изменения файлов.\n"
         "\n"
         "Опции и разделитель аргументов:");
    for (size_t i = OPT_INIT; i < G_N_ELEMENTS(cli_options); i++) {
        const char *short_name = cli_options[i].short_name;
        const char *arguments = cli_options[i].arguments;
        g_autofree char *syntax = g_strconcat(short_name ?: "", short_name ? ", " : "",
                                             cli_options[i].long_name, arguments ? " " : "",
                                             arguments ?: "", NULL);
        int padding = 32 - (int)g_utf8_strlen(syntax, -1);
        printf("  %s%*s%s\n", syntax, MAX(2, padding), "", cli_options[i].description);
    }
    puts("\n"
         "Использование:\n"
         "  swatch [-o | --once] [ПРОЕКТ | -c ПУТЬ]\n"
         "  swatch {-s|-t|-x|-r|-l} [ПРОЕКТ | -c ПУТЬ]\n"
         "  swatch {--settings|--check-config} [ПРОЕКТ | -c ПУТЬ]\n"
         "  swatch --task ИМЯ [ПРОЕКТ | -c ПУТЬ]\n"
         "  swatch --new-project\n"
         "  swatch {-i | --init} [--config ПУТЬ] ПРОЕКТ [КАТАЛОГ]\n"
         "  swatch {-v | --version}\n"
         "  swatch {-h | --help}\n"
         "\n"
         "Примеры:\n"
         "  swatch -i demo /srv/www/demo           # Создать конфиг и добавить demo в список проектов.\n"
         "  swatch demo                            # Запустить наблюдение в терминале.\n"
         "  swatch -o -c /srv/www/demo/swatch.json # Собрать CSS один раз по указанному конфигу.\n"
         "  swatch -s demo                         # Запустить demo в фоне.\n"
         "  swatch -t demo                         # Показать состояние фоновой службы.\n"
         "  swatch -l demo                         # Показать журнал фоновой службы.\n"
         "  swatch -r demo                         # Перезапустить фоновую службу.\n"
         "  swatch -x demo                         # Остановить фоновую службу.\n"
         "  swatch -- -demo                        # Запустить проект с именем -demo.\n"
         "\n"
         "SWATCH_SASS задаёт путь к другому исполняемому файлу Dart Sass.\n"
         "\n"
         "Используется:\n"
         "  Dart Sass для сборки SCSS, Lightning CSS для обработки CSS, Qt 6 для окна журнала.\n"
         "\n"
         "ПРОЕКТ — имя из ~/.config/swatch/projects.json.\n"
         "При абсолютном XDG_CONFIG_HOME используется $XDG_CONFIG_HOME/swatch/projects.json.\n"
         "Если пользовательского списка нет, Swatch читает список рядом с исполняемым файлом.\n"
         "Без имени проекта и без -c Swatch читает swatch.json из текущего каталога.\n"
         "При -i без КАТАЛОГА конфиг создаётся в текущем каталоге.\n"
         "При обычном запуске Swatch собирает настроенные CSS, JavaScript и изображения и следит за изменениями файлов до Ctrl+C.\n"
         "Настройка liveReload в конфиге включает автообновление страницы в браузере.");
}

static enum tray_action wait_in_tray(struct tray *tray)
{
    struct pollfd descriptors[] = {
        {.fd = tray_fd(tray), .events = POLLIN},
        {.fd = termination_fd, .events = POLLIN}
    };
    while (!stopped) {
        int ready = poll(descriptors, sizeof descriptors / sizeof descriptors[0], -1);
        if (stopped || (descriptors[1].revents & POLLIN))
            return TRAY_EXIT;
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0 || (descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL)))
            return TRAY_EXIT;
        if (descriptors[0].revents & POLLIN) {
            enum tray_action action = tray_read(tray);
            if (action == TRAY_START || action == TRAY_EXIT || action == TRAY_APPLY_SETTINGS || action == TRAY_SWITCH)
                return action;
        }
    }
    return TRAY_EXIT;
}

static bool interactive(json_object *config, char *root, const char *project,
                        const char *config_path, const char *fallback, struct live_settings *live, bool *apply_settings, char **next_project,
                        char *base, struct build_tasks *tasks)
{
    json_object *option = member(config, "tray");
    g_autofree char *unit = project_unit(config_path);
    const char *service_unit = getenv("SWATCH_SERVICE_UNIT");
    bool service = service_unit && strcmp(service_unit, unit) == 0;
    struct history history = {0};
    if (!service) {
        history_start(&history, unit, config_path);
        g_autoptr(GDateTime) now = g_date_time_new_now_local();
        g_autofree char *timestamp = g_date_time_format(now, "%Y-%m-%d %H:%M:%S %Z");
        printf("\n[%s] Проект: %s\n", timestamp, project);
    }
    g_autofree char *icons = bundled_path("icons");
    g_autofree char *log_path = service ? history_path(unit) : NULL;
    struct tray *tray = (!option || json_object_get_boolean(option)) ?
        tray_start(project, string(config, "description"), config_path, fallback, live->port, service ? unit : NULL, service ? log_path : history.path, icons) : NULL;

    enum tray_action action;
    bool ok;
    do {
        action = TRAY_NONE;
        ok = watch(config, root, project, live, tray, &action, base, tasks);
        if (action == TRAY_RESTART && ok && !stopped)
            puts("Перезапуск наблюдения.");
        if (action == TRAY_STOP && ok && !stopped) {
            tray_update(tray, false, false);
            puts("Наблюдение остановлено.");
            action = wait_in_tray(tray);
        }
        if (action == TRAY_SWITCH && ok && !stopped) {
            g_autofree char *selected = tray_take_selection(tray);
            // The old listener is closed. A systemd unit belongs to one config only.
            if (!selected)
                action = TRAY_START;
            else if (!service)
                *next_project = g_steal_pointer(&selected);
            else if (run((char *[]){"/proc/self/exe", "--start", "--", selected, NULL}) != 0)
                action = TRAY_START;
        }
    } while (ok && !stopped && (action == TRAY_START || action == TRAY_RESTART));

    tray_destroy(tray);
    puts("Наблюдение завершено.");
    history_stop(&history);
    *apply_settings = ok && !stopped && action == TRAY_APPLY_SETTINGS;
    return ok;
}

static int restart_current(const char *config, const char *fallback, const char *compiler)
{
    // Re-exec in the same terminal or systemd unit; the previous tray and proxy have already stopped.
    g_auto(GStrv) environment = g_get_environ();
    environment = g_environ_setenv(environment, "SWATCH_SERVICE_PROJECT", fallback, TRUE);
    if (compiler && getenv("SWATCH_SASS"))
        environment = g_environ_setenv(environment, "SWATCH_SASS", compiler, TRUE);
    puts("Перезапуск Swatch с сохранёнными настройками.");
    fflush(stdout);
    const char *binary = "/proc/self/exe";
    char *args[] = {"swatch", "--config", (char *)config, NULL};
    execve(binary, args, environment);
    perror(binary);
    return EXIT_FAILURE;
}

int main(int argc, char **argv)
{
    const char *alias = NULL, *config_arg = NULL, *project_dir = NULL, *task_name = NULL;
    enum swatch_action action = FOREGROUND;
    bool once = false, positional = false;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (positional || arg[0] != '-') {
            if (!alias)
                alias = arg;
            else if (!project_dir)
                project_dir = arg;
            else
                fail("Слишком много позиционных аргументов. См. --help.");
            continue;
        }
        enum cli_option option = option_for(arg);
        switch (option) {
            case OPT_END:
                positional = true;
                break;
            case OPT_HELP:
                show_help();
                return EXIT_SUCCESS;
            case OPT_VERSION:
                puts("Swatch " SWATCH_VERSION);
                return EXIT_SUCCESS;
            case OPT_ONCE:
                once = true;
                break;
            case OPT_CONFIG:
                if (config_arg || i + 1 == argc)
                    fail("Для --config укажи один путь. См. --help.");
                config_arg = argv[++i];
                break;
            case OPT_TASK:
                if (action != FOREGROUND || i + 1 == argc)
                    fail("Для --task укажи имя задачи и одно действие.");
                action = RUN_TASK;
                task_name = argv[++i];
                break;
            default:
                if (option == OPT_UNKNOWN)
                    fail("Неизвестная опция. См. --help.");
                if (action != FOREGROUND)
                    fail("Укажи только одно действие. См. --help.");
                action = cli_options[option].action;
        }
    }
    if (action == NEW_PROJECT) {
        if (alias || config_arg || once)
            fail("--new-project используется без дополнительных аргументов.");
        g_autofree char *editor = bundled_path("swatch-settings");
        if (!editor)
            fail("Не удалось определить путь к форме настроек.");
        char *args[] = {editor, "--new-project", NULL};
        execv(editor, args);
        perror(editor);
        return EXIT_FAILURE;
    }
    if (action == INIT && !config_arg) {
        if (once)
            fail("--init используется с именем проекта и каталогом. См. --help.");
        return init_project(alias, project_dir ?: ".", NULL);
    }
    if (project_dir && action != INIT)
        fail("Ожидается одно имя проекта. См. --help.");
    if (alias && config_arg && action != INIT)
        fail("Укажи имя проекта или --config.");
    if (once && action != FOREGROUND)
        fail("--once применяется к разовой сборке в терминале.");
    termination_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (termination_fd < 0) {
        perror("eventfd");
        return EXIT_FAILURE;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction on_stop = {.sa_handler = stop};
    sigemptyset(&on_stop.sa_mask);
    sigaction(SIGTERM, &on_stop, NULL);
    sigaction(SIGINT, &on_stop, NULL);
    signal(SIGPIPE, SIG_IGN);

    char *selected = alias && action != INIT ? project_config(alias) : NULL;
    const char *path = selected ?: (config_arg ?: "swatch.json");
    char *absolute = realpath(path, NULL);
    if (!absolute) {
        perror(path);
        return EXIT_FAILURE;
    }
    const char *fallback = alias ?: getenv("SWATCH_SERVICE_PROJECT");
    if (action == SETTINGS) {
        g_autofree char *editor = bundled_path("swatch-settings");
        if (!editor)
            fail("Не удалось определить путь к форме настроек.");
        char *args[] = {editor, absolute, (char *)(fallback ?: "Swatch"), NULL};
        execv(editor, args);
        perror(editor);
        return EXIT_FAILURE;
    }
    if (action == STOP || action == STATUS || action == LOGS) {
        int result = background(action, absolute, NULL, NULL, NULL);
        free(absolute);
        free(selected);
        return result;
    }
    char *compiler = bundled_sass();
    if (compiler)
        sass = compiler;
    json_object *config = read_config(absolute);
    validate(config);
    const char *processor = css_processor(config);
    bool lightning = strcmp(processor, "lightning") == 0;
    json_object *lightning_options = member(config, "lightningCss");
    g_autoptr(json_object) lightning_default = NULL;
    if (lightning && (!lightning_options || (json_object_is_type(lightning_options, json_type_boolean) &&
        !json_object_get_boolean(lightning_options))))
        lightning_options = lightning_default = json_object_new_boolean(true);
    if ((lightning || !member(config, "cssProcessor")) && !lightning_configure(lightning_options)) {
        json_object_put(config);
        free(absolute);
        free(selected);
        free(compiler);
        return EXIT_FAILURE;
    }
    if (lightning)
        puts("Lightning CSS включён.");
    bool autoprefixer = strcmp(processor, "autoprefixer") == 0;
    char *directory = parent(absolute);
    if (action == INIT) {
        g_autofree char *project_root = realpath(project_dir ?: ".", NULL);
        if (g_strcmp0(project_root, directory) != 0)
            fail("Файл --config для нового проекта должен находиться в его каталоге.");
    }
    const char *configured_root = string(config, "projectRoot") ?: ".";
    g_autofree char *base = g_path_is_absolute(configured_root) ?
        g_strdup(configured_root) : g_build_filename(directory, configured_root, NULL);
    if (chdir(base) == -1) {
        fprintf(stderr, "Основная папка проекта %s: %s\n", base, strerror(errno));
        return EXIT_FAILURE;
    }
    g_autofree char *resolved_base = g_get_current_dir();
    const char *display_name = string(config, "name");
    const char *project = display_name ?: (fallback ?: "Swatch");
    if (action == CHECK_CONFIG) {
        bool missing = false;
        json_object_object_foreach(member(config, "targets"), input, output) {
            (void)output;
            if (g_file_test(input, G_FILE_TEST_IS_REGULAR))
                continue;
            g_autofree char *path = g_canonicalize_filename(input, resolved_base);
            fprintf(stderr, "Проект «%s». Не найден SCSS-файл:\n%s\n", project, path);
            missing = true;
        }
        const char *entry = string(member(config, "javascript"), "entry");
        if (entry && *entry && !g_file_test(entry, G_FILE_TEST_IS_REGULAR)) {
            g_autofree char *path = g_canonicalize_filename(entry, resolved_base);
            fprintf(stderr, "Проект «%s». Не найден JavaScript-файл (javascript.entry):\n%s\n", project, path);
            missing = true;
        }
        if (missing)
            return EXIT_FAILURE;
    }
    if (autoprefixer) {
        if (!once && (action == FOREGROUND || action == CHECK_CONFIG || action == INIT ||
                      action == START || action == RESTART) && !run_autoprefixer(config, NULL, NULL, NULL))
            return EXIT_FAILURE;
        if (once || action == FOREGROUND)
            puts("Autoprefixer включён.");
    }
    const char *extra_watch = string(config, "watch");
    const bool watch_extra = json_object_object_length(member(config, "targets")) && extra_watch && *extra_watch;
    char *root = watch_extra ? realpath(extra_watch, NULL) : NULL;
    struct stat info;
    if (watch_extra && (!root || stat(root, &info) == -1 || !S_ISDIR(info.st_mode)))
        fail("Папка watch не найдена или недоступна.");
    g_autofree char *task_error = NULL;
    g_autofree char *runtime = bundled_path("autoprefixer");
    struct build_tasks *tasks = build_tasks_read(config, resolved_base, absolute, runtime, &task_error);
    if (!tasks)
        fail(task_error);
    int result;
    bool apply_settings = false;
    g_autofree char *next_project = NULL;
    if (action == RUN_TASK) {
        struct history history = {0};
        // A settings snapshot should log under the original project.
        const char *project_path = !strcmp(task_name, "images") ? g_getenv("SWATCH_IMAGE_PROJECT") : NULL;
        g_autofree char *unit = project_unit(project_path && *project_path ? project_path : absolute);
        history_start(&history, unit, absolute);
        result = build_tasks_run(tasks, task_name, task_log, NULL, task_cancelled);
        history_stop(&history);
    } else if (once) {
        bool ok = build(config, project, NULL, false);
        int js = 0;
        if (!stopped && (member(config, "javascript") || member(config, "images") ||
                         build_tasks_has_legacy_images(tasks))) {
            struct history history = {0};
            g_autofree char *unit = project_unit(absolute);
            history_start(&history, unit, absolute);
            js = build_tasks_run_builtin(tasks, task_log, NULL, task_cancelled);
            history_stop(&history);
        }
        result = ok && !js ? EXIT_SUCCESS : EXIT_FAILURE;
    } else {
        struct live_settings live = live_settings(config, resolved_base, project);
        live.tasks = tasks;
        if (action == CHECK_CONFIG)
            result = EXIT_SUCCESS;
        else if (action == INIT)
            result = init_project(alias, directory, config);
        else if (action == FOREGROUND)
            result = interactive(config, root, project, absolute, fallback ?: "Swatch", &live,
                                 &apply_settings, &next_project, resolved_base, tasks) ? EXIT_SUCCESS : EXIT_FAILURE;
        else
            result = background(action, absolute, project, alias, compiler);
        free_settings(&live);
    }
    build_tasks_free(tasks);
    json_object_put(config);
    free(root);
    free(directory);
    if (next_project && !stopped) {
        execl("/proc/self/exe", "swatch", "--", next_project, (char *)NULL);
        perror("Swatch");
        result = restart_current(absolute, fallback ?: "Swatch", compiler);
    }
    if (apply_settings && !stopped)
        result = restart_current(absolute, fallback ?: "Swatch", compiler);
    free(absolute);
    free(selected);
    free(compiler);
    return result;
}
