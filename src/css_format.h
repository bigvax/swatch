#ifndef SWATCH_CSS_FORMAT_H
#define SWATCH_CSS_FORMAT_H

#include <stdbool.h>
#include <json-c/json.h>

bool css_format(const char *path, json_object *map, const char *indent, unsigned width);

#endif
