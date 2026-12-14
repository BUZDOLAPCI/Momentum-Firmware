// SPDX-License-Identifier: GPL-3.0-or-later
/** BLE transport for the BUSY Bar's HM-10 serial service. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct IrCentral IrCentral;
typedef void (*IrCentralReceive)(void* context, const uint8_t* data, size_t size);

/**
 * Allocate the persistent client on its service thread. The peer address is in
 * the order shown in the BUSY Bar settings. All calls use the same thread.
 * Callback data expires when the callback returns.
 */
IrCentral* ir_central_alloc(
    const char* bar_name,
    const uint8_t address[6],
    IrCentralReceive receive,
    void* context);

/** Process BLE events and retry disconnected links. Call about every 25 ms. */
void ir_central_process(IrCentral* central);

/** Return true while the connection has an active notification subscription. */
bool ir_central_ready(const IrCentral* central);

/** Return the largest write supported by the negotiated ATT MTU, or zero. */
size_t ir_central_max_write(const IrCentral* central);

/**
 * Start an ATT write request. Process more BLE events before the next write.
 * A true result means that the controller accepted the request.
 */
bool ir_central_write(IrCentral* central, const uint8_t* data, size_t size);

/** Write a brief diagnostic report for the current transport state. */
void ir_central_status(const IrCentral* central, char* buffer, size_t size);
