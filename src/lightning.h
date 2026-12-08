#ifndef SWATCH_LIGHTNING_H
#define SWATCH_LIGHTNING_H

#include <stdbool.h>
#include <json-c/json.h>

/* NULL denotes the disabled backend. */
bool lightning_configure(json_object *option);
bool lightning_transform(const char *css_path, const char *map_path, bool compressed);

#endif
