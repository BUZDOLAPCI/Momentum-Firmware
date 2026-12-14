// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    IrLocalOk = 0,
    IrLocalBadArguments = 1,
    IrLocalRemoteMissing = 2,
    IrLocalButtonMissing = 3,
    IrLocalBusy = 4,
    IrLocalFailed = 5,
} IrLocalResult;

/**
 * Send one button from /ext/infrared/<remote>.ir, or validate it in check-only mode.
 *
 * The remote must be a basename without its .ir suffix. Button names are
 * matched exactly. Call from a service thread without a loader lock.
 */
uint8_t ir_local_send(const char* remote, const char* button, bool check_only);
