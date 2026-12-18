#ifndef SWATCH_BUILD_TASKS_H
#define SWATCH_BUILD_TASKS_H

#include <glib.h>
#include <json-c/json.h>

G_BEGIN_DECLS

struct build_tasks;
typedef void (*task_log_fn)(const char *message, void *data);
typedef gboolean (*task_cancel_fn)(void);

struct build_tasks *build_tasks_read(json_object *config, const char *root,
                                     const char *config_path, const char *runtime, char **error);
gboolean build_tasks_has_legacy_images(const struct build_tasks *tasks);
void build_tasks_migrate_images(struct build_tasks *tasks, task_log_fn log, void *data);
void build_tasks_schedule_builtin(struct build_tasks *tasks);
int build_tasks_run_builtin(struct build_tasks *tasks, task_log_fn log, void *data,
                               task_cancel_fn cancelled);
gboolean build_tasks_javascript_input(const struct build_tasks *tasks, const char *path);
void build_tasks_free(struct build_tasks *tasks);
gboolean build_tasks_watch(const struct build_tasks *tasks, const char *path, gboolean directory);
void build_tasks_changed(struct build_tasks *tasks, const char *path, gboolean directory);
void build_tasks_tick(struct build_tasks *tasks, task_log_fn log, void *data);
gboolean build_tasks_pending(const struct build_tasks *tasks);
void build_tasks_stop(struct build_tasks *tasks);
int build_tasks_run(struct build_tasks *tasks, const char *name, task_log_fn log,
                    void *data, task_cancel_fn cancelled);

G_END_DECLS
#endif
