#ifndef SWATCH_PHP_LOG_WATCH_H
#define SWATCH_PHP_LOG_WATCH_H

#include <glib.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include "php_log.h"

struct php_log_watch {
    gint64 offset;
    size_t anchor_size;
    char anchor[64];
    char line[2048];
    size_t length;
};

static inline int php_log_seek(FILE *file, gint64 offset)
{
#ifdef _WIN32
    return _fseeki64(file, offset, SEEK_SET);
#else
    return fseeko(file, offset, SEEK_SET);
#endif
}

static inline FILE *php_log_open(const char *path, gint64 *size)
{
    GStatBuf info;
    if (!path || !*path || g_stat(path, &info) || !S_ISREG(info.st_mode))
        return NULL;
    *size = info.st_size;
    return g_fopen(path, "rb");
}

static inline void php_log_save_anchor(struct php_log_watch *watch, FILE *file)
{
    size_t length = (size_t)MIN(watch->offset, (gint64)sizeof watch->anchor);
    watch->anchor_size = php_log_seek(file, watch->offset - length) == 0 ?
        fread(watch->anchor, 1, length, file) : 0;
}

static inline void php_log_watch_start(struct php_log_watch *watch, const char *path)
{
    const struct php_log_watch empty = {0, 0, {0}, {0}, 0};
    *watch = empty;
    gint64 size;
    FILE *file = php_log_open(path, &size);
    if (file) {
        watch->offset = size;
        php_log_save_anchor(watch, file);
        fclose(file);
    }
}

// Keep at most the first part of each line, which contains the severity and diagnostic.
static inline unsigned php_log_watch_poll(struct php_log_watch *watch, const char *path,
                                          char *latest, size_t capacity)
{
    gint64 size;
    FILE *file = php_log_open(path, &size);
    if (!file)
        return 0;
    unsigned count = 0;
    char anchor[sizeof watch->anchor];
    if (size < watch->offset || (watch->anchor_size &&
        (php_log_seek(file, watch->offset - watch->anchor_size) ||
         fread(anchor, 1, watch->anchor_size, file) != watch->anchor_size ||
         memcmp(anchor, watch->anchor, watch->anchor_size)))) {
        watch->offset = 0;
        watch->length = 0;
    }
    if (size > watch->offset && !php_log_seek(file, watch->offset)) {
        char buffer[8192];
        size_t budget = 256 * 1024;
        while (budget) {
            size_t read_size = fread(buffer, 1, MIN(budget, sizeof buffer), file);
            if (!read_size)
                break;
            budget -= read_size;
            watch->offset += read_size;
            for (size_t i = 0; i < read_size; ++i) {
                if (buffer[i] == '\n') {
                    watch->line[watch->length] = '\0';
                    if (php_log_severity(watch->line) == PHP_LOG_ERROR) {
                        ++count;
                        g_strlcpy(latest, watch->line, capacity);
                    }
                    watch->length = 0;
                } else if (buffer[i] != '\r' && watch->length + 1 < sizeof watch->line) {
                    watch->line[watch->length++] = buffer[i];
                }
            }
        }
    }
    php_log_save_anchor(watch, file);
    fclose(file);
    return count;
}

#endif
