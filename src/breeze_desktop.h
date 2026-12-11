#ifndef SWATCH_BREEZE_DESKTOP_H
#define SWATCH_BREEZE_DESKTOP_H

#include "breeze_svg.h"

#include <gio/gio.h>

#define BREEZE_PORTAL "org.freedesktop.portal.Desktop"
#define BREEZE_PORTAL_PATH "/org/freedesktop/portal/desktop"
#define BREEZE_PORTAL_SETTINGS "org.freedesktop.portal.Settings"
#define BREEZE_APPEARANCE "org.freedesktop.appearance"
#define BREEZE_XFCONF "org.xfce.Xfconf"
#define BREEZE_XFCONF_PATH "/org/xfce/Xfconf"

G_BEGIN_DECLS

gboolean breeze_is_xfce(void);
/* Returns -1 if the Xfce GTK theme is unavailable. */
int breeze_xfce_theme_dark(GDBusConnection *bus);
guint breeze_watch_xfce_theme(GDBusConnection *bus, GDBusSignalCallback callback, gpointer data);
gboolean breeze_xfce_theme_changed(GVariant *parameters);
struct breeze_palette breeze_desktop_palette(GDBusConnection *bus);
GSettings *breeze_gtk_settings(void);
char *breeze_notification_uri(const char *path, const struct breeze_palette *palette);

G_END_DECLS

#endif
