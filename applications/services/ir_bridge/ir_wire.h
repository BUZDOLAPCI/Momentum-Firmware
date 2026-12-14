// SPDX-License-Identifier: MIT
// One authenticated frame per BLE attribute. Both endpoints are little-endian Cortex-Ms.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define IR_NAME_LIMIT 64u
#define IR_KEY_BYTES 16u
#define IR_TAG_BYTES 8u
#define IR_TICKET_MS 2000u
#define IR_MAX_AGE_MS 3000u
#define IR_REPLY_TIMEOUT_MS 3500u

// Flipper issues a short-lived one-use ticket with each heartbeat and result.
// Result fields are repeated until the next request, to tolerate lost replies.
typedef enum {
    IrHello = 1,
    IrSend = 2,
    IrCheck = 3,
} IrOpcode;

typedef struct {
    uint8_t bytes[16];
} IrKey;

typedef struct {
    uint64_t ticket;
    uint32_t id;
    uint8_t opcode;
    uint8_t result;
    uint8_t device_size;
    uint8_t command_size;
    uint8_t data[2 * IR_NAME_LIMIT + IR_TAG_BYTES];
} IrFrame;

#define IR_HEADER offsetof(IrFrame, data)
#define IR_HELLO_SIZE (IR_HEADER + IR_TAG_BYTES)
_Static_assert(IR_HEADER == 16 && sizeof(IrFrame) == 152, "wire format mismatch");

// SipHash-2-4, based on the CC0 reference algorithm by Aumasson and Bernstein.
// Use memcpy for possibly unaligned input. Each provisioned pair has a random key.
static inline uint64_t ir_rotate(uint64_t a, unsigned n) {
    return (a << n) | (a >> (64 - n));
}

static inline uint64_t ir_tag(const IrKey* key, const void* input, size_t length) {
    uint64_t k0, k1;
    memcpy(&k0, key->bytes, 8);
    memcpy(&k1, key->bytes + 8, 8);
    uint64_t a = k0 ^ UINT64_C(0x736f6d6570736575);
    uint64_t b = k1 ^ UINT64_C(0x646f72616e646f6d);
    uint64_t c = k0 ^ UINT64_C(0x6c7967656e657261);
    uint64_t d = k1 ^ UINT64_C(0x7465646279746573);
    const uint8_t* src = input;
    size_t left = length;
    for(;;) {
        uint64_t word = 0;
        bool final = left < 8;
        memcpy(&word, src, final ? left : 8);
        if(final) word |= (uint64_t)length << 56;
        d ^= word;
        for(unsigned i = 0; i < (final ? 6u : 2u); ++i) {
            if(i == 2) {
                a ^= word;
                c ^= 0xff;
            }
            a += b;
            b = ir_rotate(b, 13) ^ a;
            a = ir_rotate(a, 32);
            c += d;
            d = ir_rotate(d, 16) ^ c;
            a += d;
            d = ir_rotate(d, 21) ^ a;
            c += b;
            b = ir_rotate(b, 17) ^ c;
            c = ir_rotate(c, 32);
        }
        if(final) return a ^ b ^ c ^ d;
        a ^= word;
        left -= 8;
        src += 8;
    }
}

static inline bool ir_name_valid(const char* name, bool device) {
    size_t n = strlen(name);
    if(!n || n > IR_NAME_LIMIT) return false;
    if(device && (!strcmp(name, ".") || !strcmp(name, ".."))) return false;
    for(size_t i = 0; i < n; ++i) {
        unsigned char ch = (unsigned char)name[i];
        if(ch < 32 || ch == 127 || (device && strchr("/\\:\"<>|?*", ch))) return false;
    }
    return true;
}

static inline size_t ir_seal(IrFrame* frame, const IrKey* key) {
    size_t n = IR_HEADER + frame->device_size + frame->command_size;
    uint64_t tag = ir_tag(key, frame, n);
    memcpy((uint8_t*)frame + n, &tag, sizeof(tag));
    return n + sizeof(tag);
}

static inline bool ir_open(IrFrame* frame, const IrKey* key, const void* data, size_t size) {
    if(size < IR_HELLO_SIZE || size > sizeof(*frame)) return false;
    memcpy(frame, data, size);
    if(!frame->ticket || frame->device_size > IR_NAME_LIMIT || frame->command_size > IR_NAME_LIMIT ||
       size != IR_HELLO_SIZE + frame->device_size + frame->command_size) return false;
    uint64_t tag;
    memcpy(&tag, (const uint8_t*)data + size - sizeof(tag), sizeof(tag));
    if(tag != ir_tag(key, frame, size - sizeof(tag))) return false;
    if(frame->opcode == IrHello) return size == IR_HELLO_SIZE && frame->result <= 5;
    return (frame->opcode == IrCheck || frame->opcode == IrSend) && frame->result == 0 &&
           frame->id && frame->device_size && frame->command_size &&
           !memchr(frame->data, 0, frame->device_size + frame->command_size);
}

typedef struct {
    uint64_t value;
    uint32_t issued;
} IrTicket;

static inline bool ir_ticket_valid(IrTicket ticket, uint64_t value, uint32_t now) {
    return value && ticket.value == value && (uint32_t)(now - ticket.issued) < IR_MAX_AGE_MS;
}
