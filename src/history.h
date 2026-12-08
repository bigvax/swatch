#ifndef SWATCH_HISTORY_H
#define SWATCH_HISTORY_H

#include <sys/types.h>

struct history {
    char *path;
    int original[2];
    pid_t tee[2];
};

void history_start(struct history *history, const char *unit);
void history_stop(struct history *history);

#endif
