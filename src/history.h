#ifndef SWATCH_HISTORY_H
#define SWATCH_HISTORY_H

#include <sys/types.h>

struct history {
    char *path;
    int original[2];
    pid_t tee[2];
};

char *history_path(const char *unit);
void history_start(struct history *history, const char *unit, const char *config);
void history_stop(struct history *history);

#endif
