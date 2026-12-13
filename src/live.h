#ifndef SWATCH_LIVE_H
#define SWATCH_LIVE_H

#include <stdbool.h>

enum reload_kind { RELOAD_NONE, RELOAD_CSS, RELOAD_PAGE };
struct live_server;

struct live_server *live_start(const char *upstream, unsigned port, bool lan, bool static_site);
bool live_lan_available(const struct live_server *server);
void live_notify(struct live_server *server, enum reload_kind kind);
// Returned text belongs to the caller and is freed with g_free.
char *live_take_error(struct live_server *server);
void live_stop(struct live_server *server);

#endif
