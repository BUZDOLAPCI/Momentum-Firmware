#pragma once

#include <stdbool.h>
#include <stdint.h>

/** Return a nonzero generation while GAP supports central connections. */
uint32_t gap_central_generation(void);

/** Add the bonded public identity to the controller's address resolving list. */
uint8_t gap_central_prepare_peer(const uint8_t address[6]);

/** Optional application hook for events owned by a central connection. */
bool flipper_ir_central_on_event(void* packet);
