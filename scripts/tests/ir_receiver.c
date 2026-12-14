// SPDX-License-Identifier: GPL-3.0-or-later
#include "ir_receive.h"

#include <assert.h>

static const IrKey key = {
    .bytes = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
};

static struct {
    IrReceiver* receiver;
    unsigned checks;
    unsigned sends;
    uint8_t result;
    char remote[IR_NAME_LIMIT + 1];
    char button[IR_NAME_LIMIT + 1];
} emitter;

static uint8_t emit(const char* remote, const char* button, bool check_only) {
    assert(!emitter.receiver->ticket[0].value && !emitter.receiver->ticket[1].value);
    if(check_only) {
        ++emitter.checks;
    } else {
        ++emitter.sends;
    }
    strcpy(emitter.remote, remote);
    strcpy(emitter.button, button);
    return emitter.result;
}

static void reset_emitter(IrReceiver* receiver, uint8_t result) {
    memset(&emitter, 0, sizeof(emitter));
    emitter.receiver = receiver;
    emitter.result = result;
}

static size_t request(
    IrFrame* frame,
    uint64_t ticket,
    uint32_t id,
    IrOpcode opcode,
    const char* remote,
    const char* button) {
    *frame = (IrFrame){
        .ticket = ticket,
        .id = id,
        .opcode = opcode,
        .device_size = (uint8_t)strlen(remote),
        .command_size = (uint8_t)strlen(button),
    };
    memcpy(frame->data, remote, frame->device_size);
    memcpy(frame->data + frame->device_size, button, frame->command_size);
    return ir_seal(frame, &key);
}

static bool receive(IrReceiver* receiver, const IrFrame* frame, size_t size, uint32_t now) {
    return ir_receiver_accept(receiver, &key, (const uint8_t*)frame, size, now, emit);
}

static void test_invalid_requests_preserve_ticket(void) {
    IrReceiver receiver = {0};
    reset_emitter(&receiver, IrLocalOk);
    ir_receiver_heartbeat_sent(&receiver, 100, 50);

    IrFrame frame;
    size_t size = request(&frame, 100, 42, IrSend, "Amp", "Power");
    frame.data[0] ^= 0x01;
    assert(!receive(&receiver, &frame, size, 100));
    frame.data[0] ^= 0x01;
    assert(!receive(&receiver, &frame, size - 1, 100));
    assert(!receive(&receiver, &frame, size, 50 + IR_MAX_AGE_MS));

    size = request(&frame, 200, 42, IrSend, "Amp", "Power");
    assert(!receive(&receiver, &frame, size, 100));
    size = request(&frame, 100, 42, IrHello, "", "");
    assert(!receive(&receiver, &frame, size, 100));
    assert(receiver.ticket[0].value == 100);
    assert(!receiver.id && !receiver.refresh && !emitter.checks && !emitter.sends);
}

static void test_send_routes_names_and_consumes_both_tickets(void) {
    IrReceiver receiver = {0};
    reset_emitter(&receiver, IrLocalOk);
    assert(ir_receiver_heartbeat_due(&receiver, 500));
    ir_receiver_heartbeat_sent(&receiver, 100, 500);
    assert(!ir_receiver_heartbeat_due(&receiver, 500 + IR_TICKET_MS - 1));
    assert(ir_receiver_heartbeat_due(&receiver, 500 + IR_TICKET_MS));
    ir_receiver_heartbeat_sent(&receiver, 200, 500 + IR_TICKET_MS);

    IrFrame frame;
    size_t size = request(&frame, 100, 42, IrSend, "A.V. Rack", "Volume +");
    uint32_t now = 500 + IR_TICKET_MS + 1;
    assert(receive(&receiver, &frame, size, now));
    assert(receiver.id == 42 && receiver.result == IrLocalOk);
    assert(ir_receiver_heartbeat_due(&receiver, now));
    assert(emitter.sends == 1 && !emitter.checks);
    assert(strcmp(emitter.remote, "A.V. Rack") == 0);
    assert(strcmp(emitter.button, "Volume +") == 0);

    assert(!receive(&receiver, &frame, size, now));
    size = request(&frame, 200, 43, IrSend, "A.V. Rack", "Power");
    assert(!receive(&receiver, &frame, size, now));
    assert(receiver.id == 42 && emitter.sends == 1);
}

static void test_dry_run_and_bad_arguments(void) {
    IrReceiver receiver = {0};
    reset_emitter(&receiver, IrLocalButtonMissing);
    ir_receiver_heartbeat_sent(&receiver, 100, 10);

    IrFrame frame;
    size_t size = request(&frame, 100, 42, IrCheck, "Amp", "Power");
    assert(receive(&receiver, &frame, size, 20));
    assert(receiver.id == 42 && receiver.result == IrLocalButtonMissing);
    assert(emitter.checks == 1 && !emitter.sends);
    assert(strcmp(emitter.remote, "Amp") == 0 && strcmp(emitter.button, "Power") == 0);
    assert(!receive(&receiver, &frame, size, 20));

    ir_receiver_heartbeat_sent(&receiver, 200, 30);
    size = request(&frame, 200, 43, IrSend, "../Amp", "Power");
    assert(receive(&receiver, &frame, size, 40));
    assert(receiver.id == 43 && receiver.result == IrLocalBadArguments);
    assert(emitter.checks == 1 && !emitter.sends);
    assert(!receive(&receiver, &frame, size, 40));
}

static void test_wraparound_and_offline_recovery(void) {
    IrReceiver receiver = {0};
    reset_emitter(&receiver, IrLocalOk);
    ir_receiver_heartbeat_sent(&receiver, 100, UINT32_MAX - 100);
    assert(!ir_receiver_heartbeat_due(&receiver, 10));

    IrFrame frame;
    size_t size = request(&frame, 100, 42, IrSend, "Amp", "Power");
    assert(receive(&receiver, &frame, size, 10));
    ir_receiver_heartbeat_sent(&receiver, 200, 20);
    ir_receiver_heartbeat_sent(&receiver, 300, 20 + IR_TICKET_MS);

    ir_receiver_offline(&receiver);
    uint32_t now = 30 + IR_TICKET_MS;
    assert(ir_receiver_heartbeat_due(&receiver, now));
    assert(receiver.id == 42 && receiver.result == IrLocalOk);
    size = request(&frame, 200, 43, IrSend, "Amp", "Power");
    assert(!receive(&receiver, &frame, size, now));
    size = request(&frame, 300, 44, IrSend, "Amp", "Power");
    assert(!receive(&receiver, &frame, size, now));

    ir_receiver_heartbeat_sent(&receiver, 400, now);
    assert(!ir_receiver_heartbeat_due(&receiver, now));
    assert(!receive(&receiver, &frame, size, now));
    size = request(&frame, 400, 45, IrSend, "Amp", "Power");
    assert(receive(&receiver, &frame, size, now));
    assert(receiver.id == 45 && emitter.sends == 2 && !emitter.checks);
}

int main(void) {
    test_invalid_requests_preserve_ticket();
    test_send_routes_names_and_consumes_both_tickets();
    test_dry_run_and_bad_arguments();
    test_wraparound_and_offline_recovery();
    return 0;
}
