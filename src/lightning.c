#define _GNU_SOURCE
#include "lightning.h"
#include "lightningcss.h"

#include <errno.h>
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
    char *query = NULL;
    size_t length = 0;
    FILE *buffer = open_memstream(&query, &length);
    if (!buffer) {
        perror("Lightning CSS");
        return false;
    }
    bool ok = true;
    for (size_t i = 0; i < json_object_array_length(browsers); i++) {
        json_object *value = json_object_array_get_idx(browsers, i);
        const char *item = json_object_is_type(value, json_type_string) ? json_object_get_string(value) : NULL;
        if (!item || !*item || strlen(item) != (size_t)json_object_get_string_len(value)) {
            fputs("lightningCss.browsers должен содержать непустые строки.\n", stderr);
            ok = false;
            break;
        }
        if (fprintf(buffer, "%s%s", i ? ", " : "", item) < 0) {
            ok = false;
            break;
        }
    }
    if (fclose(buffer) != 0)
        ok = false;
    CssError *error = NULL;
    if (ok)
        ok = lightningcss_browserslist_to_targets(query, &targets, &error);
    free(query);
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
    FILE *file = fopen(path, "rb");
    if (!file)
        return NULL;
    char *data = NULL;
    long size;
    if (fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) < 0 || fseek(file, 0, SEEK_SET) != 0)
        goto done;
    data = malloc((size_t)size + 1);
    if (!data)
        goto done;
    if (fread(data, 1, (size_t)size, file) != (size_t)size) {
        free(data);
        data = NULL;
        errno = EIO;
        goto done;
    }
    data[size] = '\0';
    *length = (size_t)size;
done:
    int saved = errno;
    fclose(file);
    errno = saved;
    return data;
}

static bool write_file(const char *path, RawString data, const char *suffix)
{
    FILE *file = fopen(path, "wb");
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
    char *css = read_file(css_path, &css_length);
    if (!css) {
        perror(css_path);
        return false;
    }

    bool ok = false;
    char *map = NULL;
    const char *annotation = NULL;
    CssError *error = NULL;
    StyleSheet *sheet = NULL;
    ToCssResult result = {0};
    if (map_path) {
        map = read_file(map_path, &map_length);
        if (!map) {
            perror(map_path);
            goto done;
        }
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
    free(map);
    free(css);
    return ok;
}
