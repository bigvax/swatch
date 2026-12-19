#ifndef SWATCH_TRAY_H
#define SWATCH_TRAY_H

#include <stdbool.h>

enum tray_action { TRAY_NONE, TRAY_START, TRAY_STOP, TRAY_RESTART, TRAY_EXIT, TRAY_APPLY_SETTINGS, TRAY_SWITCH };

struct tray;
struct tray *tray_start(const char *project, const char *summary, const char *config, const char *fallback, unsigned port,
                        const char *journal_unit, const char *history_path, const char *icons);
void tray_update(struct tray *tray, bool running, bool proxy_ready);
int tray_fd(const struct tray *tray);
enum tray_action tray_read(const struct tray *tray);
char *tray_take_selection(struct tray *tray);
void tray_destroy(struct tray *tray);

#endif
