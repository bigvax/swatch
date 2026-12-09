#ifndef SWATCH_LIVE_H
#define SWATCH_LIVE_H

#include <stdbool.h>

#define LIVE_PATH "/__swatch/"
#define LIVE_OPEN_PATH LIVE_PATH "open"

enum reload_kind { RELOAD_NONE, RELOAD_SOFT, RELOAD_HARD };
struct live_server;

struct live_server *live_start(const char *upstream, unsigned port);
void live_notify(struct live_server *server, enum reload_kind kind);
void live_stop(struct live_server *server);

#endif
