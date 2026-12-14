// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ir_local.h"
#include "ir_wire.h"

typedef struct {
    IrTicket ticket[2];
    uint32_t id;
    uint8_t result;
    bool refresh;
} IrReceiver;

typedef uint8_t (*IrReceiverEmit)(const char* remote, const char* button, bool check_only);

static inline void ir_receiver_offline(IrReceiver* receiver) {
    memset(receiver->ticket, 0, sizeof(receiver->ticket));
    receiver->refresh = true;
}

static inline bool ir_receiver_heartbeat_due(const IrReceiver* receiver, uint32_t now) {
    return receiver->refresh || !receiver->ticket[0].value ||
           now - receiver->ticket[0].issued >= IR_TICKET_MS;
}

static inline void
    ir_receiver_heartbeat_sent(IrReceiver* receiver, uint64_t ticket, uint32_t now) {
    receiver->ticket[1] = receiver->ticket[0];
    receiver->ticket[0] = (IrTicket){.value = ticket, .issued = now};
    receiver->refresh = false;
}

static inline bool ir_receiver_accept(
    IrReceiver* receiver,
    const IrKey* key,
    const uint8_t* bytes,
    size_t size,
    uint32_t now,
    IrReceiverEmit emit) {
    IrFrame request;
    if(!ir_open(&request, key, bytes, size) || request.opcode == IrHello) return false;
    if(!ir_ticket_valid(receiver->ticket[0], request.ticket, now) &&
       !ir_ticket_valid(receiver->ticket[1], request.ticket, now))
        return false;

    // Invalidate both tickets before touching the emitter, even on failure.
    memset(receiver->ticket, 0, sizeof(receiver->ticket));
    char remote[IR_NAME_LIMIT + 1] = {0};
    char button[IR_NAME_LIMIT + 1] = {0};
    memcpy(remote, request.data, request.device_size);
    memcpy(button, request.data + request.device_size, request.command_size);
    receiver->id = request.id;
    receiver->result = ir_name_valid(remote, true) && ir_name_valid(button, false) ?
                           emit(remote, button, request.opcode == IrCheck) :
                           IrLocalBadArguments;
    receiver->refresh = true;
    return true;
}
