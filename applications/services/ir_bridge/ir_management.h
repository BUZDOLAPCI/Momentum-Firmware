// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ir_central.h"

typedef struct IrManagement IrManagement;

/** Optional PC management service. A missing or malformed key disables it. */
IrManagement* ir_management_alloc(void);
void ir_management_accept(IrManagement* service, const uint8_t* data, size_t size);
void ir_management_process(IrManagement* service, IrCentral* central, uint32_t now);
