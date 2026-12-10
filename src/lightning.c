#include "lightning.h"
#include "lightningcss.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>

static Targets targets;

static bool report_error(CssError *error)
{
    fprintf(stderr, "Lightning CSS: %s\n", lightningcss_error_message(error));
    lightningcss_error_free(error);
    return false;
}

static bool configure_browsers(json_object *browsers)
{
    if (!json_object_is_type(browsers, json_type_array) || json_object_array_length(browsers) == 0) {
        fputs("lightningCss.browsers должен быть непустым массивом строк Browserslist.\n", stderr);
        return false;
    }
    g_autoptr(GString) query = g_string_new(NULL);
    for (size_t i = 0; i < json_object_array_length(browsers); i++) {
        json_object *value = json_object_array_get_idx(browsers, i);
        const char *item = json_object_is_type(value, json_type_string) ? json_object_get_string(value) : NULL;
        if (!item || !*item || strlen(item) != (size_t)json_object_get_string_len(value)) {
            fputs("lightningCss.browsers должен содержать непустые строки.\n", stderr);
            return false;
        }
        if (i)
            g_string_append(query, ", ");
        g_string_append(query, item);
    }
    CssError *error = NULL;
    bool ok = lightningcss_browserslist_to_targets(query->str, &targets, &error);
    return error ? report_error(error) : ok;
}

bool lightning_configure(json_object *option)
{
    if (!option || (json_object_is_type(option, json_type_boolean) && !json_object_get_boolean(option)))
        return true;
    json_object *browsers = NULL;
    if (json_object_is_type(option, json_type_object)) {
        if (json_object_object_get_ex(option, "browsers", &browsers))
            return configure_browsers(browsers);
    } else if (!json_object_is_type(option, json_type_boolean)) {
        fputs("lightningCss должен быть true, false или объектом с полем browsers.\n", stderr);
        return false;
    }
    CssError *error = NULL;
    if (!lightningcss_browserslist_to_targets("last 2 versions", &targets, &error))
        return report_error(error);
    return true;
}

static char *read_file(const char *path, size_t *length)
{
    char *data = NULL;
    g_autoptr(GError) error = NULL;
    if (!g_file_get_contents(path, &data, length, &error)) {
        fprintf(stderr, "Lightning CSS: %s\n", error->message);
        return NULL;
    }
    return data;
}

static bool write_file(const char *path, RawString data, const char *suffix)
{
    FILE *file = g_fopen(path, "wb");
    if (!file) {
        perror(path);
        return false;
    }
    bool ok = (!data.len || fwrite(data.text, 1, data.len, file) == data.len) &&
              (!suffix || fputs(suffix, file) >= 0);
    if (fclose(file) != 0)
        ok = false;
    if (!ok)
        perror(path);
    return ok;
}

bool lightning_transform(const char *css_path, const char *map_path, bool compressed)
{
    size_t css_length = 0, map_length = 0;
    g_autofree char *css = read_file(css_path, &css_length);
    if (!css)
        return false;

    bool ok = false;
    g_autofree char *map = NULL;
    const char *annotation = NULL;
    CssError *error = NULL;
    StyleSheet *sheet = NULL;
    ToCssResult result = {0};
    if (map_path) {
        map = read_file(map_path, &map_length);
        if (!map)
            goto done;
        /* Keep Sass's URL, including percent encoding in the output filename. */
        const char *marker = "/*# sourceMappingURL=";
        for (const char *found = strstr(css, marker); found; found = strstr(found + 1, marker))
            annotation = found;
        if (!annotation) {
            fputs("Lightning CSS: в CSS отсутствует ссылка на карту Sass.\n", stderr);
            goto done;
        }
        css_length = (size_t)(annotation - css);
    }

    const char *slash = strrchr(css_path, '/');
    ParseOptions parse = {.filename = slash ? slash + 1 : css_path};
    sheet = lightningcss_stylesheet_parse(css, css_length, parse, &error);
    if (!sheet)
        goto done;
    char *unused_symbols[] = {NULL};
    TransformOptions transform = {.targets = targets, .unused_symbols = unused_symbols};
    if (!lightningcss_stylesheet_transform(sheet, transform, &error))
        goto done;
    ToCssOptions print = {
        .minify = compressed,
        .source_map = map_path != NULL,
        .input_source_map = map,
        .input_source_map_len = map_length,
        .targets = targets,
    };
    result = lightningcss_stylesheet_to_css(sheet, print, &error);
    if (error)
        goto done;
    ok = (!map_path || write_file(map_path, result.map, NULL)) &&
         write_file(css_path, result.code, annotation);

done:
    if (error)
        report_error(error);
    if (result.code.text || result.map.text)
        lightningcss_to_css_result_free(result);
    if (sheet)
        lightningcss_stylesheet_free(sheet);
    return ok;
}
