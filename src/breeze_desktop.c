#include "breeze_desktop.h"

static gboolean desktop_is(const char *name)
{
    const char *desktop = g_getenv("XDG_CURRENT_DESKTOP");
    g_auto(GStrv) names = desktop ? g_strsplit(desktop, ":", -1) : NULL;
    for (char **entry = names; entry && *entry; ++entry)
        if (g_ascii_strcasecmp(*entry, name) == 0)
            return TRUE;
    return FALSE;
}

GSettings *breeze_gtk_settings(void)
{
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ?
        g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE) : NULL;
    return schema ? g_settings_new_full(schema, NULL, NULL) : NULL;
}

static gboolean dark_theme_name(const char *theme)
{
    g_autofree char *lower = g_ascii_strdown(theme, -1);
    return strstr(lower, "dark") != NULL;
}

gboolean breeze_is_xfce(void)
{
    return desktop_is("XFCE");
}

int breeze_xfce_theme_dark(GDBusConnection *bus)
{
    if (!bus || !breeze_is_xfce())
        return -1;

    const char *override = g_getenv("GTK_THEME");
    if (override && *override)
        return dark_theme_name(override);

    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, BREEZE_XFCONF, BREEZE_XFCONF_PATH,
        BREEZE_XFCONF, "GetProperty", g_variant_new("(ss)", "xsettings", "/Net/ThemeName"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 250, NULL, NULL);
    g_autoptr(GVariant) value = NULL;
    if (reply)
        g_variant_get(reply, "(v)", &value);
    return value && g_variant_is_of_type(value, G_VARIANT_TYPE_STRING) ?
        dark_theme_name(g_variant_get_string(value, NULL)) : -1;
}

guint breeze_watch_xfce_theme(GDBusConnection *bus, GDBusSignalCallback callback, gpointer data)
{
    return bus && breeze_is_xfce() ? g_dbus_connection_signal_subscribe(bus,
        BREEZE_XFCONF, BREEZE_XFCONF, NULL, BREEZE_XFCONF_PATH, "xsettings",
        G_DBUS_SIGNAL_FLAGS_NONE, callback, data, NULL) : 0;
}

gboolean breeze_xfce_theme_changed(GVariant *parameters)
{
    if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ssv)")) &&
        !g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ss)")))
        return FALSE;
    const char *path;
    g_variant_get_child(parameters, 1, "&s", &path);
    return g_str_equal(path, "/Net/ThemeName");
}

static gboolean gtk_theme_is_dark(void)
{
    const char *override = g_getenv("GTK_THEME");
    if (override && *override)
        return dark_theme_name(override);

    g_autofree char *theme = NULL;
    g_autoptr(GSettings) settings = breeze_gtk_settings();
    if (settings) {
        g_autoptr(GSettingsSchema) schema = NULL;
        g_object_get(settings, "settings-schema", &schema, NULL);
        if (g_settings_schema_has_key(schema, "color-scheme")) {
            g_autofree char *preference = g_settings_get_string(settings, "color-scheme");
            if (g_str_equal(preference, "prefer-dark") || g_str_equal(preference, "prefer-light"))
                return g_str_equal(preference, "prefer-dark");
        }
        if (g_settings_schema_has_key(schema, "gtk-theme"))
            theme = g_settings_get_string(settings, "gtk-theme");
    }
    return theme && dark_theme_name(theme);
}

static void read_kde_colors(struct breeze_palette *palette)
{
    g_autofree char *path = g_build_filename(g_get_user_config_dir(), "kdeglobals", NULL);
    g_autoptr(GKeyFile) config = g_key_file_new();
    if (!g_key_file_load_from_file(config, path, G_KEY_FILE_NONE, NULL))
        return;

    const struct { enum breeze_color role; const char *group, *key; } entries[] = {
        {BREEZE_TEXT, "Colors:Window", "ForegroundNormal"},
        {BREEZE_BACKGROUND, "Colors:Window", "BackgroundNormal"},
        {BREEZE_HIGHLIGHT, "Colors:Selection", "BackgroundNormal"},
        {BREEZE_HIGHLIGHTED_TEXT, "Colors:Selection", "ForegroundNormal"},
        {BREEZE_ACCENT, "General", "AccentColor"},
        {BREEZE_POSITIVE, "Colors:Window", "ForegroundPositive"},
        {BREEZE_NEUTRAL, "Colors:Window", "ForegroundNeutral"},
        {BREEZE_NEGATIVE, "Colors:Window", "ForegroundNegative"},
    };
    for (size_t i = 0; i < G_N_ELEMENTS(entries); ++i) {
        g_autofree char *value = g_key_file_get_string(config, entries[i].group, entries[i].key, NULL);
        guint red, green, blue;
        if (value && sscanf(value, "%3u,%3u,%3u", &red, &green, &blue) == 3 &&
            red <= 255 && green <= 255 && blue <= 255)
            g_snprintf(palette->colors[entries[i].role], sizeof palette->colors[0],
                       "#%02x%02x%02x", red, green, blue);
        else if (entries[i].role == BREEZE_ACCENT)
            memcpy(palette->colors[BREEZE_ACCENT], palette->colors[BREEZE_HIGHLIGHT], sizeof palette->colors[0]);
    }
}

struct breeze_palette breeze_desktop_palette(GDBusConnection *bus)
{
    const char *appearance[] = { BREEZE_APPEARANCE, NULL };
    g_autoptr(GVariant) reply = bus ? g_dbus_connection_call_sync(bus, BREEZE_PORTAL, BREEZE_PORTAL_PATH,
        BREEZE_PORTAL_SETTINGS, "ReadAll", g_variant_new("(^as)", appearance),
        G_VARIANT_TYPE("(a{sa{sv}})"), G_DBUS_CALL_FLAGS_NONE, 300, NULL, NULL) : NULL;
    g_autoptr(GVariant) entries = reply ? g_variant_get_child_value(reply, 0) : NULL;
    g_autoptr(GVariant) preferences = entries ?
        g_variant_lookup_value(entries, BREEZE_APPEARANCE, G_VARIANT_TYPE_VARDICT) : NULL;
    guint scheme = 0;
    if (preferences)
        g_variant_lookup(preferences, "color-scheme", "u", &scheme);
    // The portal can report a different scheme while Xfce is applying a GTK theme.
    const int xfce_dark = breeze_xfce_theme_dark(bus);
    struct breeze_palette palette = breeze_default_palette(xfce_dark >= 0 ? xfce_dark :
        scheme == 1 || (scheme != 2 && gtk_theme_is_dark()));
    if (desktop_is("KDE"))
        read_kde_colors(&palette);
    double red, green, blue;
    if (preferences && g_variant_lookup(preferences, "accent-color", "(ddd)", &red, &green, &blue) &&
        red >= 0 && red <= 1 && green >= 0 && green <= 1 && blue >= 0 && blue <= 1) {
        g_snprintf(palette.colors[BREEZE_ACCENT], sizeof palette.colors[0], "#%02x%02x%02x",
                   (unsigned)(red * 255 + .5), (unsigned)(green * 255 + .5), (unsigned)(blue * 255 + .5));
        memcpy(palette.colors[BREEZE_HIGHLIGHT], palette.colors[BREEZE_ACCENT], sizeof palette.colors[0]);
    }
    return palette;
}

char *breeze_notification_uri(const char *path, const struct breeze_palette *palette)
{
    g_autofree char *svg = NULL;
    if (!path || !g_file_get_contents(path, &svg, NULL, NULL))
        return NULL;

    g_autofree char *themed = breeze_recolor(svg, palette);
    const char *runtime = g_getenv("XDG_RUNTIME_DIR");
    if (themed && runtime && g_path_is_absolute(runtime)) {
        g_autofree char *directory = g_build_filename(runtime, "swatch-icons", NULL);
        g_autofree char *digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, themed, -1);
        g_autofree char *name = g_strconcat(digest, ".svg", NULL);
        g_autofree char *rendered = g_build_filename(directory, name, NULL);
        if (g_file_test(rendered, G_FILE_TEST_IS_REGULAR) ||
            (g_mkdir_with_parents(directory, 0700) == 0 &&
             g_file_set_contents_full(rendered, themed, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL)))
            return g_filename_to_uri(rendered, NULL, NULL);
    }
    return g_filename_to_uri(path, NULL, NULL);
}
