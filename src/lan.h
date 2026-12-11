#ifndef SWATCH_LAN_H
#define SWATCH_LAN_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// IPv4 addresses and masks use host byte order.
typedef void (*lan_address_fn)(const char *text, uint32_t address, uint32_t mask, void *data);

bool lan_is_private(uint32_t address);
void lan_foreach_address(lan_address_fn callback, void *data);

#ifdef __cplusplus
}
#endif

#endif
