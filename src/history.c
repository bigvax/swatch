#define _GNU_SOURCE
#include "history.h"

#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void reap(pid_t child)
{
    while (waitpid(child, NULL, 0) < 0 && errno == EINTR)
        ;
}

void history_stop(struct history *history)
{
    fflush(NULL);
    for (int i = 0; i < 2; i++) {
        if (history->tee[i] <= 0)
            continue;
        while (dup2(history->original[i], STDOUT_FILENO + i) < 0) {
            if (errno != EINTR) {
                close(STDOUT_FILENO + i);
                break;
            }
        }
        close(history->original[i]);
    }
    for (int i = 0; i < 2; i++)
        if (history->tee[i] > 0)
            reap(history->tee[i]);
    g_free(history->path);
    *history = (struct history){0};
}

static bool mirror(struct history *history, int index, const char *viewer, const char *config)
{
    int fd = STDOUT_FILENO + index;
    int saved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (saved < 0)
        return false;
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) < 0) {
        close(saved);
        return false;
    }
    posix_spawn_file_actions_t spawn;
    int error = posix_spawn_file_actions_init(&spawn);
    pid_t child = -1;
    if (!error) {
        error = posix_spawn_file_actions_adddup2(&spawn, ends[0], STDIN_FILENO);
        if (!error)
            error = posix_spawn_file_actions_adddup2(&spawn, saved, STDOUT_FILENO);
        if (!error) {
            extern char **environ;
            char *args[] = {(char *)viewer, "--mirror", history->path, (char *)config, NULL};
            error = posix_spawn(&child, args[0], &spawn, NULL, args, environ);
        }
        posix_spawn_file_actions_destroy(&spawn);
    }
    close(ends[0]);
    bool ok = !error && dup2(ends[1], fd) >= 0;
    close(ends[1]);
    if (ok) {
        history->original[index] = saved;
        history->tee[index] = child;
        return true;
    }
    close(saved);
    if (!error)
        reap(child);
    return false;
}

char *history_path(const char *unit)
{
    g_autofree char *filename = g_strdup_printf("%s.log", unit);
    return g_build_filename(g_get_user_state_dir(), "swatch", filename, NULL);
}

void history_start(struct history *history, const char *unit, const char *config)
{
    history->path = history_path(unit);
    g_autofree char *directory = g_path_get_dirname(history->path);
    if (g_mkdir_with_parents(directory, 0700) == 0) {
        int log = open(history->path, O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
        if (log >= 0) {
            struct stat info;
            bool regular = fstat(log, &info) == 0 && S_ISREG(info.st_mode);
            close(log);
            fflush(NULL);
            g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
            g_autofree char *dir = exe ? g_path_get_dirname(exe) : NULL;
            g_autofree char *viewer = dir ? g_build_filename(dir, "swatch-log", NULL) : NULL;
            if (regular && viewer && mirror(history, 0, viewer, config) && mirror(history, 1, viewer, config))
                return;
        }
    }
    history_stop(history);
    fputs("Swatch: не удалось открыть журнал наблюдения.\n", stderr);
}
