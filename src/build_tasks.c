#include "build_tasks.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#ifdef G_OS_WIN32
#include <io.h>
#include <windows.h>
#else
#include <sys/file.h>
#include <unistd.h>
#endif

#define DEBOUNCE (200 * G_TIME_SPAN_MILLISECOND)
#define LOG_LIMIT (128 * 1024)

struct task_capture {
    struct build_task *task;
    GByteArray *bytes;
    gboolean done, truncated;
};

struct build_task {
    struct build_tasks *owner;
    char *name, *lock_path;
    char *js_entry, *js_output, *js_map;
    char **argv, **paths;
    GSubprocess *process;
    struct task_capture output[2];
    GCancellable *read_cancel;
    gint64 deadline;
    int lock, status;
    gboolean stopping, exited, optimize_svg;
};

struct build_tasks {
    GPtrArray *entries;
    GMainContext *context;
    char *root, *runtime;
    task_log_fn log;
    void *log_data;
    gboolean watches_files;
    struct build_task *javascript, *images;
};

static void release_task(struct build_task *task)
{
    g_clear_object(&task->process);
    for (guint i = 0; i < G_N_ELEMENTS(task->output); ++i)
        g_clear_pointer(&task->output[i].bytes, g_byte_array_unref);
    g_clear_object(&task->read_cancel);
    if (task->lock >= 0) {
        g_close(task->lock, NULL);
        task->lock = -1;
    }
}

static void free_task(gpointer data)
{
    struct build_task *task = data;
    release_task(task);
    g_free(task->name);
    g_free(task->lock_path);
    g_free(task->js_entry);
    g_free(task->js_output);
    g_free(task->js_map);
    g_strfreev(task->argv);
    g_strfreev(task->paths);
    g_free(task);
}

static char *comparison_path(const char *path, const char *root)
{
    char *canonical = g_canonicalize_filename(path, root);
#ifdef G_OS_WIN32
    g_strdelimit(canonical, "\\", '/');
    char *folded = g_utf8_casefold(canonical, -1);
    g_free(canonical);
    return folded;
#else
    return canonical;
#endif
}

static gboolean under(const char *path, const char *directory)
{
    const size_t length = strlen(directory);
    return g_str_has_prefix(path, directory) && (!path[length] || path[length] == '/' || directory[length - 1] == '/');
}

static gboolean readable_string(json_object *value)
{
    return json_object_is_type(value, json_type_string) &&
        (size_t)json_object_get_string_len(value) == strlen(json_object_get_string(value)) &&
        g_utf8_validate(json_object_get_string(value), -1, NULL);
}

static char **read_list(json_object *array, const char *root)
{
    if (!json_object_is_type(array, json_type_array) || !json_object_array_length(array))
        return NULL;
    g_auto(GStrv) values = g_new0(char *, json_object_array_length(array) + 1);
    g_autofree char *base = root ? comparison_path(root, NULL) : NULL;
    for (size_t i = 0; i < json_object_array_length(array); ++i) {
        json_object *item = json_object_array_get_idx(array, i);
        if (!readable_string(item))
            return NULL;
        const char *value = json_object_get_string(item);
        if ((!i || root) && !*value)
            return NULL;
        if (root && (g_path_is_absolute(value) || strpbrk(value, "\\:*?")))
            return NULL;
        values[i] = root ? comparison_path(value, root) : g_strdup(value);
        if (root && !under(values[i], base))
            return NULL;
    }
    return g_steal_pointer(&values);
}

static struct build_task *new_task(struct build_tasks *tasks, const char *name)
{
    struct build_task *task = g_new0(struct build_task, 1);
    task->owner = tasks;
    task->name = g_strdup(name);
    task->lock = -1;
    g_ptr_array_add(tasks->entries, task);
    return task;
}

static gboolean relative_path(const char *path)
{
    return *path && !g_path_is_absolute(path) && !strpbrk(path, "\\:*?\r\n");
}

static gboolean js_extension(const char *path)
{
    const char *extension = strrchr(path, '.');
    return extension && (!g_ascii_strcasecmp(extension, ".js") ||
                         !g_ascii_strcasecmp(extension, ".mjs") ||
                         !g_ascii_strcasecmp(extension, ".cjs"));
}

static char *node_binary(const char *runtime)
{
    char *node;
#ifdef G_OS_WIN32
    node = g_build_filename(runtime, "node.exe", NULL);
#else
    node = g_build_filename(runtime, "node", NULL);
    if (!g_file_test(node, G_FILE_TEST_IS_EXECUTABLE)) {
        g_free(node);
        node = g_strdup("node");
    }
#endif
    return node;
}

static gboolean image_path(json_object *item)
{
    if (!readable_string(item)) return FALSE;
    const char *path = json_object_get_string(item);
    if (!relative_path(path)) return FALSE;
    g_auto(GStrv) parts = g_strsplit(path, "/", -1);
    for (char **p = parts; *p; p++)
        if (!**p || !strcmp(*p, ".") || !strcmp(*p, "..")) return FALSE;
    return TRUE;
}

static gboolean read_images(struct build_tasks *tasks, json_object *options,
                            const char *runtime, char **error)
{
    if (!json_object_is_type(options, json_type_object)) {
        *error = g_strdup("В images ожидается объект с настройками изображений.");
        return FALSE;
    }
    json_object *input = json_object_object_get(options, "input");
    json_object *output = json_object_object_get(options, "output");
    if (!image_path(input) || !image_path(output)) {
        *error = g_strdup("Укажи относительные пути images.input и images.output внутри проекта без завершающего слеша.");
        return FALSE;
    }
    g_autofree char *src = comparison_path(json_object_get_string(input), tasks->root);
    g_autofree char *dest = comparison_path(json_object_get_string(output), tasks->root);
    g_autofree char *source = g_build_filename(tasks->root, json_object_get_string(input), NULL);
    if (under(src, dest) || under(dest, src) || !g_file_test(source, G_FILE_TEST_IS_DIR)) {
        *error = g_strdup("Проверь исходную папку. Папки изображений не должны пересекаться.");
        return FALSE;
    }
    json_object *item;
    const char *keys[] = {"quality", "width", "height", "thumbnail"};
    for (size_t i = 0; i < G_N_ELEMENTS(keys); i++) {
        if (json_object_object_get_ex(options, keys[i], &item) &&
            (!json_object_is_type(item, json_type_int) || json_object_get_int(item) < (i ? 0 : 1) ||
             json_object_get_int(item) > (i ? 16384 : 100))) {
            *error = g_strdup_printf("Проверь значение images.%s.", keys[i]);
            return FALSE;
        }
    }
    if (json_object_object_get_ex(options, "thumbnails", &item)) {
        if (!json_object_is_type(item, json_type_array) || json_object_get_int(json_object_object_get(options, "thumbnail"))) {
            *error = g_strdup("Используй либо массив images.thumbnails, либо размер images.thumbnail.");
            return FALSE;
        }
        g_autoptr(GHashTable) used = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        for (size_t i = 0; i < json_object_array_length(item); ++i) {
            json_object *row = json_object_array_get_idx(item, i);
            json_object *size = json_object_object_get(row, "size");
            json_object *suffix = json_object_object_get(row, "suffix");
            const char *text = readable_string(suffix) ? json_object_get_string(suffix) : "";
            gboolean valid = *text && g_utf8_strlen(text, -1) <= 40;
            for (const char *c = text; valid && *c; c = g_utf8_next_char(c))
                valid = *c == '-' || *c == '_' || g_unichar_isalnum(g_utf8_get_char(c));
            if (!valid || !json_object_is_type(size, json_type_int) || json_object_get_int(size) < 1 ||
                json_object_get_int(size) > 16384 || !g_hash_table_add(used, g_utf8_strdown(text, -1))) {
                *error = g_strdup_printf("Миниатюра %zu. Укажи размер от 1 до 16384 и уникальный суффикс до 40 знаков из букв, цифр, дефиса и подчёркивания.", i + 1);
                return FALSE;
            }
        }
    }
    if (json_object_object_get_ex(options, "caseFolders", &item)) {
        if (!json_object_is_type(item, json_type_object)) {
            *error = g_strdup("В images.caseFolders ожидаются правила регистра по папкам.");
            return FALSE;
        }
        const char *modes[] = {"keep", "lower", "upper", "first", NULL};
        json_object_object_foreach(item, folder, rule) {
            json_object *path = json_object_new_string(folder);
            gboolean valid = image_path(path) && under(folder, json_object_get_string(input)) &&
                json_object_is_type(rule, json_type_object);
            json_object_put(path);
            if (valid) {
                json_object_object_foreach(rule, field, value) {
                    if (!strcmp(field, "name") || !strcmp(field, "extension"))
                        valid = readable_string(value) && (g_strv_contains(modes, json_object_get_string(value)) ||
                            (!strcmp(field, "name") && !strcmp(json_object_get_string(value), "words")));
                    else if (!strcmp(field, "skipMixed"))
                        valid = json_object_is_type(value, json_type_boolean);
                    else if (!strcmp(field, "separators"))
                        valid = readable_string(value);
                    else valid = FALSE;
                    if (!valid) break;
                }
            }
            if (!valid) {
                *error = g_strdup_printf("Проверь правило регистра images.caseFolders для папки %s.", folder);
                return FALSE;
            }
        }
    }
    // A legacy global format is not permission to convert anything.
    if (json_object_object_get_ex(options, "convertFolders", &item)) {
        if (!json_object_is_type(item, json_type_object)) {
            *error = g_strdup("В images.convertFolders ожидаются пары «папка в проекте → формат».");
            return FALSE;
        }
        const char *formats[] = {"webp", "webp-lossless", "avif", "original", NULL};
        json_object_object_foreach(item, folder, format) {
            json_object *name = json_object_new_string(folder);
            gboolean valid = image_path(name) && under(folder, json_object_get_string(input));
            json_object_put(name);
            if (!valid || !readable_string(format) || !g_strv_contains(formats, json_object_get_string(format))) {
                *error = g_strdup("Проверь папку в images.convertFolders и формат копии (webp, webp-lossless, avif или original).");
                return FALSE;
            }
        }
    }
    if (json_object_object_get_ex(options, "exclude", &item)) {
        gboolean ok = json_object_is_type(item, json_type_array);
        for (size_t i = 0; ok && i < json_object_array_length(item); i++)
            ok = image_path(json_object_array_get_idx(item, i));
        if (!ok) {
            *error = g_strdup("В images.exclude ожидается список относительных путей.");
            return FALSE;
        }
    }
    if (json_object_object_get_ex(options, "watch", &item) && !json_object_is_type(item, json_type_boolean)) {
        *error = g_strdup("В images.watch укажи true или false.");
        return FALSE;
    }
    const char *flags[] = {"optimizeSvg", "removeStale", "removeRenamed", "removeMissing"};
    for (size_t i = 0; i < G_N_ELEMENTS(flags); i++) {
        if (json_object_object_get_ex(options, flags[i], &item) && !json_object_is_type(item, json_type_boolean)) {
            *error = g_strdup_printf("В images.%s укажи true или false.", flags[i]);
            return FALSE;
        }
    }
    struct build_task *task = tasks->images = new_task(tasks, "images");
    task->optimize_svg = json_object_get_boolean(json_object_object_get(options, "optimizeSvg"));
    if (!json_object_object_get_ex(options, "watch", &item) || json_object_get_boolean(item)) {
        task->paths = g_new0(char *, 2);
        task->paths[0] = g_steal_pointer(&src);
        tasks->watches_files = TRUE;
    }
    task->argv = g_new0(char *, 4);
    task->argv[0] = node_binary(runtime);
    task->argv[1] = g_build_filename(runtime, "images.cjs", NULL);
    task->argv[2] = g_strdup(json_object_to_json_string_ext(options, JSON_C_TO_STRING_PLAIN));
    return TRUE;
}

static gboolean read_javascript(struct build_tasks *tasks, json_object *options,
                                const char *runtime, char **error)
{
    if (!json_object_is_type(options, json_type_object)) {
        *error = g_strdup("javascript должен быть объектом с настройками сборки.");
        return FALSE;
    }
    json_object *entry_value = json_object_object_get(options, "entry");
    json_object *output_value = json_object_object_get(options, "output");
    const char *entry = readable_string(entry_value) ? json_object_get_string(entry_value) : "";
    const char *output = readable_string(output_value) ? json_object_get_string(output_value) : "";
    g_autofree char *base = comparison_path(tasks->root, NULL);
    g_autofree char *input = comparison_path(entry, tasks->root);
    g_autofree char *bundle = comparison_path(output, tasks->root);
    if (!relative_path(entry) || !relative_path(output) || !js_extension(entry) ||
        !js_extension(output) || !under(input, base) || !under(bundle, base) || !strcmp(input, bundle)) {
        *error = g_strdup("javascript.entry и javascript.output должны указывать на разные файлы .js, .mjs или .cjs внутри проекта.");
        return FALSE;
    }
    const char *flags[] = {"minify", "sourceMap"};
    for (guint i = 0; i < G_N_ELEMENTS(flags); ++i) {
        json_object *value = NULL;
        if (json_object_object_get_ex(options, flags[i], &value) && !json_object_is_type(value, json_type_boolean)) {
            *error = g_strdup_printf("javascript.%s должен быть true или false.", flags[i]);
            return FALSE;
        }
    }
    struct build_task *task = tasks->javascript = new_task(tasks, "javascript");
    task->js_entry = g_steal_pointer(&input);
    task->js_output = g_steal_pointer(&bundle);
    task->js_map = g_strconcat(task->js_output, ".map", NULL);
    json_object *watch = NULL;
    if (json_object_object_get_ex(options, "watch", &watch)) {
        if (!json_object_is_type(watch, json_type_array) ||
            (json_object_array_length(watch) && !(task->paths = read_list(watch, tasks->root)))) {
            *error = g_strdup("javascript.watch должен быть списком относительных путей внутри проекта.");
            return FALSE;
        }
    } else {
        task->paths = g_new0(char *, 2);
        task->paths[0] = g_path_get_dirname(task->js_entry);
    }
    tasks->watches_files |= task->paths != NULL;
    task->argv = g_new0(char *, 7);
    task->argv[0] = node_binary(runtime);
    task->argv[1] = g_build_filename(runtime, "javascript.cjs", NULL);
    task->argv[2] = g_strdup(entry);
    task->argv[3] = g_strdup(output);
    task->argv[4] = g_strdup(json_object_get_boolean(json_object_object_get(options, "minify")) ? "1" : "0");
    json_object *map = NULL;
    const gboolean source_map = !json_object_object_get_ex(options, "sourceMap", &map) || json_object_get_boolean(map);
    task->argv[5] = g_strdup(source_map ? "1" : "0");
    return TRUE;
}

struct build_tasks *build_tasks_read(json_object *config, const char *root,
                                     const char *config_path, const char *runtime, char **error)
{
    struct build_tasks *tasks = g_new0(struct build_tasks, 1);
    tasks->entries = g_ptr_array_new_with_free_func(free_task);
    tasks->context = g_main_context_new();
    tasks->root = g_strdup(root);
    tasks->runtime = g_strdup(runtime);
    g_autofree char *config_key = NULL;
    json_object *javascript = NULL, *entries = NULL;
    if (json_object_object_get_ex(config, "javascript", &javascript) &&
        !read_javascript(tasks, javascript, runtime, error))
        goto invalid;
    json_object *images = NULL;
    if (json_object_object_get_ex(config, "images", &images) && !read_images(tasks, images, runtime, error))
        goto invalid;
    if (!json_object_object_get_ex(config, "tasks", &entries))
        goto locks;
    if (!json_object_is_type(entries, json_type_object)) {
        *error = g_strdup("tasks должен быть объектом с именованными задачами.");
        goto invalid;
    }
    json_object_object_foreach(entries, name, options) {
        if (!*name || !g_utf8_validate(name, -1, NULL) || strpbrk(name, "\r\n\t") ||
            !json_object_is_type(options, json_type_object)) {
            *error = g_strdup("У каждой задачи в tasks должны быть имя и объект настроек.");
            break;
        }
        if (tasks->images && !strcmp(name, "images")) {
            *error = g_strdup("Имя задачи tasks.images занято обработкой изображений.");
            break;
        }
        if (tasks->javascript && !strcmp(name, "javascript")) {
            *error = g_strdup("Имя задачи tasks.javascript используется встроенной сборкой JavaScript.");
            break;
        }
        struct build_task *task = new_task(tasks, name);
        task->argv = read_list(json_object_object_get(options, "command"), NULL);
        if (!task->argv) {
            *error = g_strdup_printf("tasks.%s.command должен быть массивом из программы и её аргументов.", name);
            break;
        }
        json_object *watch = NULL;
        if (json_object_object_get_ex(options, "watch", &watch)) {
            if (json_object_is_type(watch, json_type_array) && json_object_array_length(watch) == 0)
                continue;
            task->paths = read_list(watch, root);
            if (!task->paths) {
                *error = g_strdup_printf("tasks.%s.watch должен быть списком относительных путей внутри проекта.", name);
                break;
            }
            tasks->watches_files = TRUE;
        }
    }
    if (*error)
        goto invalid;

locks:
    config_key = comparison_path(config_path, NULL);
    for (guint i = 0; i < tasks->entries->len; ++i) {
        struct build_task *task = g_ptr_array_index(tasks->entries, i);
        // A manual run from Settings uses a temporary configuration but shares
        // the output directory and manifest with the active watcher.
        g_autofree char *output = task == tasks->images
            ? comparison_path(json_object_get_string(json_object_object_get(images, "output")), root)
            : NULL;
        g_autofree char *key = g_strconcat(output ? output : config_key, "\n", task->name, NULL);
        g_autofree char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, key, -1);
        task->lock_path = g_build_filename(g_get_user_state_dir(), "swatch", "tasks", hash, NULL);
    }
    return tasks;

invalid:
    build_tasks_free(tasks);
    return NULL;
}

static gboolean matches(const struct build_task *task, const char *path, gboolean directory)
{
    if (task == task->owner->images && !directory) {
        const char *ext = strrchr(path, '.');
        const char *types[] = {".jpg", ".jpeg", ".png", ".gif", ".webp", ".avif", NULL};
        g_autofree char *suffix = ext ? g_ascii_strdown(ext, -1) : NULL;
        if (!suffix || (!g_strv_contains(types, suffix) && !(task->optimize_svg && !strcmp(suffix, ".svg")))) return FALSE;
    }
    if (task->js_output && !directory &&
        (!strcmp(path, task->js_output) || !strcmp(path, task->js_map)))
        return FALSE;
    if (task->js_entry && task->paths &&
        (!strcmp(path, task->js_entry) || (directory && under(task->js_entry, path))))
        return TRUE;
    for (char **watched = task->paths; watched && *watched; ++watched)
        if (under(path, *watched) || (directory && under(*watched, path)))
            return TRUE;
    return FALSE;
}

gboolean build_tasks_javascript_input(const struct build_tasks *tasks, const char *path)
{
    if (!tasks || !tasks->javascript || !js_extension(path))
        return FALSE;
    g_autofree char *canonical = comparison_path(path, tasks->root);
    return matches(tasks->javascript, canonical, FALSE);
}

gboolean build_tasks_has_legacy_images(const struct build_tasks *tasks)
{
    g_autoptr(GDir) directory = g_dir_open(tasks->root, 0, NULL);
    if (!directory)
        return FALSE;
    const char *name;
    while ((name = g_dir_read_name(directory)))
        if (g_regex_match_simple("^\\.swatch-images-[0-9a-f]{16}\\.json$", name, 0, 0))
            return TRUE;
    return FALSE;
}

// Run once at project startup even when image processing is disabled.
void build_tasks_migrate_images(struct build_tasks *tasks, task_log_fn log, void *data)
{
    if (!build_tasks_has_legacy_images(tasks))
        return;
    g_autofree char *node = node_binary(tasks->runtime);
    g_autofree char *script = g_build_filename(tasks->runtime, "images.cjs", NULL);
    const char *argv[] = {node, script, "--migrate", NULL};
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
    g_subprocess_launcher_set_cwd(launcher, tasks->root);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) process = g_subprocess_launcher_spawnv(launcher, argv, &error);
    g_autofree char *output = NULL, *errors = NULL;
    if (process && g_subprocess_communicate_utf8(process, NULL, NULL, &output, &errors, &error)) {
        g_auto(GStrv) lines = g_strsplit(output, "\n", -1);
        for (guint i = 0; lines[i]; ++i)
            if (*g_strchomp(lines[i])) log(lines[i], data);
        if (g_subprocess_get_successful(process))
            return;
    }
    g_autofree char *message = g_strdup_printf("Error: Перенос состояния изображений: %s",
        error ? error->message : errors && *errors ? g_strchomp(errors) : "не удалось завершить перенос.");
    log(message, data);
}

void build_tasks_schedule_builtin(struct build_tasks *tasks)
{
    if (tasks->images && tasks->images->paths)
        tasks->images->deadline = g_get_monotonic_time();
    if (tasks->javascript)
        tasks->javascript->deadline = g_get_monotonic_time();
}

int build_tasks_run_builtin(struct build_tasks *tasks, task_log_fn log, void *data,
                               task_cancel_fn cancelled)
{
    build_tasks_migrate_images(tasks, log, data);
    int result = tasks->javascript ? build_tasks_run(tasks, "javascript", log, data, cancelled) : 0;
    if (tasks->images && !(cancelled && cancelled())) {
        int status = build_tasks_run(tasks, "images", log, data, cancelled);
        if (!result) result = status;
    }
    return result;
}

gboolean build_tasks_watch(const struct build_tasks *tasks, const char *path, gboolean directory)
{
    if (!tasks->watches_files)
        return FALSE;
    g_autofree char *canonical = comparison_path(path, tasks->root);
    for (guint i = 0; i < tasks->entries->len; ++i)
        if (matches(g_ptr_array_index(tasks->entries, i), canonical, directory))
            return TRUE;
    return FALSE;
}

void build_tasks_changed(struct build_tasks *tasks, const char *path, gboolean directory)
{
    if (!tasks->watches_files)
        return;
    g_autofree char *canonical = comparison_path(path, tasks->root);
    for (guint i = 0; i < tasks->entries->len; ++i) {
        struct build_task *task = g_ptr_array_index(tasks->entries, i);
        if (matches(task, canonical, directory))
            task->deadline = g_get_monotonic_time() + DEBOUNCE;
    }
}

enum lock_result { LOCKED, BUSY, LOCK_ERROR };

static enum lock_result lock_task(struct build_task *task)
{
    g_autofree char *directory = g_path_get_dirname(task->lock_path);
    if (g_mkdir_with_parents(directory, 0700) < 0)
        return LOCK_ERROR;
#ifdef G_OS_WIN32
    task->lock = g_open(task->lock_path, O_CREAT | O_RDWR | _O_NOINHERIT, 0600);
    if (task->lock < 0)
        return LOCK_ERROR;
    OVERLAPPED range = {0};
    if (LockFileEx((HANDLE)_get_osfhandle(task->lock), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                   0, 1, 0, &range))
        return LOCKED;
    gboolean busy = GetLastError() == ERROR_LOCK_VIOLATION;
#else
    task->lock = g_open(task->lock_path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (task->lock < 0)
        return LOCK_ERROR;
    if (flock(task->lock, LOCK_EX | LOCK_NB) == 0)
        return LOCKED;
    gboolean busy = errno == EWOULDBLOCK;
#endif
    release_task(task);
    return busy ? BUSY : LOCK_ERROR;
}

static void log_message(const struct build_task *task, const char *prefix, const char *message)
{
    g_autofree char *line = g_strdup_printf("%sЗадача «%s»: %s", prefix, task->name, message);
    task->owner->log(line, task->owner->log_data);
}

static void log_output(const struct task_capture *capture, const char *prefix)
{
    const struct build_task *task = capture->task;
    if (capture->truncated)
        log_message(task, "Warning: ", "в журнале сохранён только конец вывода (128 КиБ).");
    if (!capture->bytes->len)
        return;
    g_autofree char *text = g_utf8_make_valid((const char *)capture->bytes->data, capture->bytes->len);
    g_auto(GStrv) lines = g_strsplit_set(text, "\r\n", -1);
    for (char **line = lines; *line; ++line)
        if (**line)
            log_message(task, prefix, *line);
}

static void complete_task(struct build_task *task)
{
    if (!task->exited || !task->output[0].done || !task->output[1].done)
        return;
    if (!task->stopping) {
        log_output(&task->output[0], task->status ? "Error: " : "");
        log_output(&task->output[1], task->status ? "Error: " : "Warning: ");
        g_autofree char *status = g_strdup_printf("код выхода %d.", task->status);
        log_message(task, task->status ? "Error: " : "Ok: ", status);
    }
    release_task(task);
}

static void read_output(GObject *source, GAsyncResult *result, gpointer data)
{
    struct task_capture *capture = data;
    struct build_task *task = capture->task;
    GInputStream *stream = G_INPUT_STREAM(source);
    g_autoptr(GBytes) bytes = g_input_stream_read_bytes_finish(stream, result, NULL);
    gsize size = 0;
    const void *chunk = bytes ? g_bytes_get_data(bytes, &size) : NULL;
    if (!size) {
        capture->done = TRUE;
        complete_task(task);
        return;
    }
    if (capture->bytes->len + size > LOG_LIMIT) {
        g_byte_array_remove_range(capture->bytes, 0, capture->bytes->len + size - LOG_LIMIT);
        capture->truncated = TRUE;
    }
    g_byte_array_append(capture->bytes, chunk, size);
    g_main_context_push_thread_default(task->owner->context);
    g_input_stream_read_bytes_async(stream, 4096, G_PRIORITY_DEFAULT, task->read_cancel, read_output, capture);
    g_main_context_pop_thread_default(task->owner->context);
}

static void task_finished(GObject *source, GAsyncResult *result, gpointer data)
{
    struct build_task *task = data;
    gboolean waited = g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
    task->status = waited && g_subprocess_get_if_exited(task->process) ?
        g_subprocess_get_exit_status(task->process) : 1;
    task->exited = TRUE;
    complete_task(task);
}

static enum lock_result start_task(struct build_task *task)
{
    task->status = 1;
    const enum lock_result lock = lock_task(task);
    if (lock != LOCKED) {
        if (lock == LOCK_ERROR)
            log_message(task, "Error: ", "не удалось заблокировать задачу.");
        return lock;
    }
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
    g_subprocess_launcher_set_cwd(launcher, task->owner->root);
    g_autoptr(GError) error = NULL;
    task->process = g_subprocess_launcher_spawnv(launcher, (const gchar *const *)task->argv, &error);
    if (!task->process) {
        task->status = 127;
        log_message(task, "Error: ", error->message);
        release_task(task);
        return LOCK_ERROR;
    }
    log_message(task, "", "запуск.");
    task->stopping = task->exited = FALSE;
    task->read_cancel = g_cancellable_new();
    g_main_context_push_thread_default(task->owner->context);
    g_subprocess_wait_async(task->process, NULL, task_finished, task);
    GInputStream *streams[] = {
        g_subprocess_get_stdout_pipe(task->process),
        g_subprocess_get_stderr_pipe(task->process),
    };
    for (guint i = 0; i < G_N_ELEMENTS(streams); ++i) {
        struct task_capture *capture = &task->output[i];
        *capture = (struct task_capture){ .task = task, .bytes = g_byte_array_new() };
        g_input_stream_read_bytes_async(streams[i], 4096, G_PRIORITY_DEFAULT,
                                        task->read_cancel, read_output, capture);
    }
    g_main_context_pop_thread_default(task->owner->context);
    return LOCKED;
}

gboolean build_tasks_pending(const struct build_tasks *tasks)
{
    for (guint i = 0; i < tasks->entries->len; ++i) {
        struct build_task *task = g_ptr_array_index(tasks->entries, i);
        if (task->process || task->deadline)
            return TRUE;
    }
    return FALSE;
}

void build_tasks_tick(struct build_tasks *tasks, task_log_fn log, void *data)
{
    tasks->log = log;
    tasks->log_data = data;
    for (unsigned i = 0; i < 32 && g_main_context_iteration(tasks->context, FALSE); ++i)
        ;
    const gint64 now = g_get_monotonic_time();
    for (guint i = 0; i < tasks->entries->len; ++i) {
        struct build_task *task = g_ptr_array_index(tasks->entries, i);
        if (!task->process && task->deadline && task->deadline <= now)
            task->deadline = start_task(task) == BUSY ? now + DEBOUNCE : 0;
    }
}

void build_tasks_stop(struct build_tasks *tasks)
{
    for (guint i = 0; i < tasks->entries->len; ++i) {
        struct build_task *task = g_ptr_array_index(tasks->entries, i);
        task->deadline = 0;
        if (task->process) {
            task->stopping = TRUE;
            g_cancellable_cancel(task->read_cancel);
            if (!task->exited)
                g_subprocess_force_exit(task->process);
        }
    }
    while (build_tasks_pending(tasks))
        g_main_context_iteration(tasks->context, TRUE);
}

void build_tasks_free(struct build_tasks *tasks)
{
    if (!tasks)
        return;
    build_tasks_stop(tasks);
    g_ptr_array_unref(tasks->entries);
    g_main_context_unref(tasks->context);
    g_free(tasks->root);
    g_free(tasks->runtime);
    g_free(tasks);
}

int build_tasks_run(struct build_tasks *tasks, const char *name, task_log_fn log,
                    void *data, task_cancel_fn cancelled)
{
    tasks->log = log;
    tasks->log_data = data;
    for (guint i = 0; i < tasks->entries->len; ++i) {
        struct build_task *task = g_ptr_array_index(tasks->entries, i);
        if (strcmp(name, task->name))
            continue;
        const enum lock_result started = start_task(task);
        if (started == BUSY)
            log_message(task, "Error: ", "уже выполняется.");
        while (task->process) {
            if (cancelled && cancelled()) {
                build_tasks_stop(tasks);
                return 130;
            }
            if (!g_main_context_iteration(tasks->context, FALSE))
                g_usleep(20000);
        }
        return task->status;
    }
    g_autofree char *message = g_strdup_printf("Error: Задача «%s» не найдена.", name);
    log(message, data);
    return 1;
}
