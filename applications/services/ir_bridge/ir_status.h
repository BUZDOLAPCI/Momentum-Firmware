// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdint.h>
#include "ir_central.h"

typedef struct {
    uint32_t last_update;
    uint32_t snapshot_hash;
    uint8_t writes;
} IrStatusLogger;

void ir_status_write(IrStatusLogger* logger, const IrCentral* central, uint32_t now);
