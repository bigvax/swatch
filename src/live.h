#ifndef SWATCH_LIVE_H
#define SWATCH_LIVE_H

#include <stdbool.h>
#include <glib.h>
#include <json-c/json.h>

enum reload_kind { RELOAD_NONE, RELOAD_CSS, RELOAD_PAGE };
enum css_mode { CSS_AUTO, CSS_STYLES, CSS_PAGE };
const char *live_css_mode(json_object *options, enum css_mode *mode);
enum reload_kind live_css_event(enum css_mode mode, bool compiled);
struct live_server;

const char *live_routes(json_object *options, const char *base, GHashTable **routes, const char *project);
struct live_server *live_start(const char *upstream, unsigned port, bool lan, bool static_site, GHashTable *routes);
bool live_lan_available(const struct live_server *server);
void live_notify(struct live_server *server, enum reload_kind kind);
// Returned text belongs to the caller and is freed with g_free.
char *live_take_error(struct live_server *server);
void live_stop(struct live_server *server);

#endif
