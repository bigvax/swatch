#ifndef SWATCH_BREEZE_SVG_H
#define SWATCH_BREEZE_SVG_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum breeze_color {
    BREEZE_TEXT, BREEZE_BACKGROUND, BREEZE_HIGHLIGHT, BREEZE_HIGHLIGHTED_TEXT,
    BREEZE_ACCENT, BREEZE_POSITIVE, BREEZE_NEUTRAL, BREEZE_NEGATIVE, BREEZE_COLOR_COUNT
};

struct breeze_palette {
    char colors[BREEZE_COLOR_COUNT][8];
};

static inline struct breeze_palette breeze_default_palette(int dark)
{
    const struct breeze_palette light = {{
        "#232629", "#eff0f1", "#3daee9", "#ffffff", "#3daee9", "#27ae60", "#f67400", "#da4453"
    }};
    const struct breeze_palette dark_palette = {{
        "#fcfcfc", "#202326", "#3daee9", "#fcfcfc", "#3daee9", "#27ae60", "#f67400", "#da4453"
    }};
    return dark ? dark_palette : light;
}

// Breeze marks the stylesheet that supplies currentColor. Keep the rest of the SVG byte-for-byte.
static inline char *breeze_recolor(const char *svg, const struct breeze_palette *palette)
{
    const char *style = strstr(svg, "id=\"current-color-scheme\"");
    if (!style)
        style = strstr(svg, "id='current-color-scheme'");
    const char *start = style ? strchr(style, '>') : NULL;
    const char *end = start ? strstr(start, "</style>") : NULL;
    if (!end)
        return NULL;

    static const char *const names[] = {
        "Text", "Background", "Highlight", "HighlightedText",
        "Accent", "PositiveText", "NeutralText", "NegativeText"
    };
    size_t prefix = (size_t)(start + 1 - svg);
    char sheet[BREEZE_COLOR_COUNT * 64];
    size_t length = 0;
    for (size_t i = 0; i < BREEZE_COLOR_COUNT; ++i) {
        int count = snprintf(sheet + length, sizeof sheet - length, ".ColorScheme-%s { color:%s; }\n",
                             names[i], palette->colors[i]);
        if (count < 0 || (size_t)count >= sizeof sheet - length)
            return NULL;
        length += (size_t)count;
    }

    char *result = (char *)malloc(prefix + length + strlen(end) + 1);
    if (!result)
        return NULL;
    memcpy(result, svg, prefix);
    memcpy(result + prefix, sheet, length);
    strcpy(result + prefix + length, end);
    return result;
}

#endif
