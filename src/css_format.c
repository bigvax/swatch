#include "css_format.h"

#include <glib.h>
#include <stdint.h>
#include <string.h>

struct indentation { size_t before, after; };
struct css_state {
    char quote;
    unsigned groups, custom_blocks;
    bool comment, escaped, boundary, custom;
};

static void scan_line(struct css_state *state, const char *line, const char *end)
{
    for (const char *p = line; p < end; p++) {
        char c = *p;
        char next = p + 1 < end ? p[1] : '\0';
        if (state->comment) {
            if (c == '*' && next == '/') {
                state->comment = false;
                p++;
            }
        } else if (state->escaped) {
            state->escaped = false;
            if (c == '\r' && next == '\n')
                p++;
        } else if (c == '\\') {
            state->escaped = true;
            state->boundary = false;
        } else if (state->quote) {
            if (c == state->quote)
                state->quote = '\0';
        } else if (c == '/' && next == '*') {
            state->comment = true;
            p++;
        } else if (c == '\'' || c == '"') {
            state->quote = c;
            state->boundary = false;
        } else if (c == '(' || c == '[') {
            state->groups++;
            state->boundary = false;
        } else if (state->groups) {
            if (c == ')' || c == ']')
                state->groups--;
        } else if (state->custom && c == '{') {
            state->custom_blocks++;
        } else if (state->custom && state->custom_blocks) {
            if (c == '}')
                state->custom_blocks--;
        } else if (c == '{' || c == '}' || c == ';') {
            state->boundary = true;
            state->custom = false;
        } else if (!g_ascii_isspace(c)) {
            if (state->boundary && c == '-' && next == '-')
                state->custom = true;
            state->boundary = false;
        }
    }
}

static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static bool read_column(const char **cursor, int64_t *delta)
{
    uint64_t value = 0;
    for (unsigned shift = 0; shift <= 30; shift += 5) {
        const char c = **cursor;
        const char *digit = c ? strchr(alphabet, c) : NULL;
        if (!digit)
            return false;
        (*cursor)++;
        unsigned part = (unsigned)(digit - alphabet);
        value |= (uint64_t)(part & 31) << shift;
        if (!(part & 32)) {
            *delta = value & 1 ? -(int64_t)(value >> 1) : (int64_t)(value >> 1);
            return true;
        }
    }
    return false;
}

static void write_column(GString *result, int64_t delta)
{
    uint64_t value = delta < 0 ? (uint64_t)-delta * 2 + 1 : (uint64_t)delta * 2;
    do {
        unsigned part = value & 31;
        value >>= 5;
        g_string_append_c(result, alphabet[part | (value ? 32 : 0)]);
    } while (value);
}

/* Only generated columns change. Source coordinates and line breaks stay intact. */
static bool update_map(json_object *map, const GArray *indents)
{
    json_object *field = NULL;
    if (!json_object_object_get_ex(map, "mappings", &field) || !json_object_is_type(field, json_type_string))
        return false;
    const char *cursor = json_object_get_string(field);
    g_autoptr(GString) adjusted = g_string_sized_new(strlen(cursor));
    size_t line = 0;
    int64_t original = 0, previous = 0;
    while (*cursor) {
        if (*cursor == ';' || *cursor == ',') {
            if (*cursor == ';') {
                line++;
                original = previous = 0;
            }
            g_string_append_c(adjusted, *cursor++);
            continue;
        }
        int64_t delta;
        if (!read_column(&cursor, &delta))
            return false;
        original += delta;
        if (original < 0 || original > INT32_MAX)
            return false;
        int64_t column = original;
        if (line < indents->len) {
            struct indentation edit = g_array_index(indents, struct indentation, line);
            if (edit.before != edit.after) {
                if (column < (int64_t)edit.before)
                    column = column * (int64_t)edit.after / (int64_t)edit.before;
                else
                    column += (int64_t)edit.after - (int64_t)edit.before;
            }
        }
        write_column(adjusted, column - previous);
        previous = column;
        size_t suffix = strcspn(cursor, ",;");
        g_string_append_len(adjusted, cursor, suffix);
        cursor += suffix;
    }
    return json_object_object_add(map, "mappings", json_object_new_string(adjusted->str)) == 0;
}

bool css_format(const char *path, json_object *map, const char *indent, unsigned width)
{
    if (!indent || strcmp(indent, "native") == 0)
        return true;
    bool tabs = strcmp(indent, "tabs") == 0;
    if (!tabs && width == 2)
        return true;
    g_autofree char *css = NULL;
    gsize length;
    if (!g_file_get_contents(path, &css, &length, NULL))
        return false;
    g_autoptr(GString) output = g_string_sized_new(length);
    g_autoptr(GArray) indents = map ? g_array_new(false, false, sizeof(struct indentation)) : NULL;
    struct css_state state = {.boundary = true};
    bool changed = false;
    for (const char *line = css, *limit = css + length; line < limit;) {
        const char *newline = memchr(line, '\n', (size_t)(limit - line));
        const char *end = newline ? newline + 1 : limit;
        struct indentation edit = {0};
        if (state.boundary && !state.comment && !state.quote && !state.groups && !state.custom) {
            size_t spaces = strspn(line, " ");
            if (spaces && spaces % 2 == 0 && line + spaces < end && !g_ascii_isspace(line[spaces])) {
                edit.before = spaces;
                edit.after = spaces / 2 * width;
                for (size_t i = 0; i < edit.after; i++)
                    g_string_append_c(output, tabs ? '\t' : ' ');
                changed = true;
            }
        }
        if (indents)
            g_array_append_val(indents, edit);
        g_string_append_len(output, line + edit.before, end - line - edit.before);
        scan_line(&state, line, end);
        line = end;
    }
    return !changed || ((!map || update_map(map, indents))
        && g_file_set_contents(path, output->str, output->len, NULL));
}
