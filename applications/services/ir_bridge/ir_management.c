// SPDX-License-Identifier: GPL-3.0-or-later
#include "ir_management.h"
#include <furi.h>
#include <furi_hal.h>
#include <rpc/rpc.h>
#include <storage/storage.h>
#include <stdatomic.h>

#define MANAGEMENT_KEY EXT_PATH("apps_data/busy_ir/management.key")
#define RPC_IDLE_MS    40000u
#define CHALLENGE_MS   45000u

typedef enum {
    ManagementOpen = 1,
    ManagementData = 2,
    ManagementClose = 3,
} ManagementOp;

// All frames fit one ATT packet. The sender chooses a fresh 96-bit nonce.
// The high bit partitions client and device nonces. Replies echo the
// request nonce inside the authenticated plaintext to bind both directions.
typedef struct {
    uint8_t token[12];
    uint32_t sequence;
    uint8_t op;
    uint8_t length;
    uint8_t reserved[2];
    uint8_t data[188];
} ManagementBody;

typedef struct {
    uint8_t iv[12];
    uint8_t ciphertext[sizeof(ManagementBody)];
    uint8_t tag[16];
} ManagementFrame;

_Static_assert(sizeof(ManagementFrame) == 236, "invalid management packet");

struct IrManagement {
    uint32_t key[8];
    uint8_t challenge[16];
    uint32_t issued;
    uint32_t advertised;
    bool valid;
    bool pending;
    uint32_t next;
    uint8_t last_iv[12];
    ManagementFrame reply;
    Rpc* rpc;
    RpcSession* session;
    FuriStreamBuffer* output;
    atomic_bool abort;
    atomic_bool closing;
};

IrManagement* ir_management_alloc(void) {
    IrManagement* service = calloc(1, sizeof(IrManagement));
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool ok = storage_file_open(file, MANAGEMENT_KEY, FSAM_READ, FSOM_OPEN_EXISTING) &&
              storage_file_size(file) == sizeof(service->key) &&
              storage_file_read(file, service->key, sizeof(service->key)) == sizeof(service->key);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    if(!ok) {
        free(service);
        return NULL;
    }
    memcpy(service->challenge, "FPR1", 4);
    service->rpc = furi_record_open(RECORD_RPC);
    service->output = furi_stream_buffer_alloc(2048, 1);
    atomic_init(&service->abort, false);
    atomic_init(&service->closing, false);
    return service;
}

// The RPC worker owns the producer side. It may deliver a directory or a
// file larger than the queue. End backpressure on disconnect or a stalled PC.
static void management_output(void* context, uint8_t* data, size_t size) {
    IrManagement* service = context;
    uint32_t progress = furi_get_tick();
    while(size && !atomic_load(&service->abort)) {
        const size_t sent = furi_stream_buffer_send(service->output, data, size, 100);
        if(sent) {
            data += sent;
            size -= sent;
            progress = furi_get_tick();
        } else if(furi_get_tick() - progress > 20000u) {
            atomic_store(&service->abort, true);
        }
    }
}

static void management_abort(void* context) {
    IrManagement* service = context;
    atomic_store(&service->abort, true);
}

static void management_terminated(void* context) {
    IrManagement* service = context;
    atomic_store(&service->closing, false);
}

static void management_reset(IrManagement* service) {
    if(service->session) {
        atomic_store(&service->abort, true);
        atomic_store(&service->closing, true);
        rpc_session_close(service->session);
        service->session = NULL;
    }
    service->next = 0;
    service->valid = false;
    service->pending = false;
}

static bool management_open(IrManagement* service) {
    if(atomic_load(&service->closing) || memmgr_get_free_heap() < 24576) return false;
    service->session = rpc_session_open(service->rpc, RpcOwnerBusyBar);
    if(!service->session) return false;
    furi_stream_buffer_reset(service->output);
    atomic_store(&service->abort, false);
    rpc_session_set_context(service->session, service);
    rpc_session_set_send_bytes_callback(service->session, management_output);
    rpc_session_set_close_callback(service->session, management_abort);
    rpc_session_set_terminated_callback(service->session, management_terminated);
    return true;
}

void ir_management_accept(IrManagement* service, const uint8_t* data, size_t size) {
    if(!service || !service->valid || size != sizeof(ManagementFrame) || (data[0] & 0x80))
        return;
    const ManagementFrame* in = (const ManagementFrame*)data;
    ManagementBody body;
    const uint8_t* key = (const uint8_t*)service->key;
    if(furi_hal_crypto_gcm_decrypt_and_verify(
           key, in->iv, NULL, 0, in->ciphertext, (uint8_t*)&body, sizeof(body), in->tag) !=
           FuriHalCryptoGCMStateOk ||
       memcmp(body.token, service->challenge + 4, 12) || body.length > sizeof(body.data) ||
       body.reserved[0] || body.reserved[1])
        return;
    const uint32_t now = furi_get_tick();
    if(now - service->issued >= (service->session ? RPC_IDLE_MS : CHALLENGE_MS)) return;
    if(service->next && body.sequence == service->next - 1 &&
       !memcmp(in->iv, service->last_iv, sizeof(in->iv))) {
        // A missing HTTP or ATT response must never execute the same command twice.
        service->pending = true;
        return;
    }
    if(body.sequence != service->next || body.sequence == UINT32_MAX) return;

    bool ok = false;
    if(!service->session) {
        if(body.op != ManagementOpen || body.length) return;
        ok = management_open(service);
    } else if(body.op == ManagementClose && !body.length) {
        management_reset(service);
        return;
    } else if(body.op == ManagementData) {
        ok = !body.length ||
             rpc_session_feed(service->session, body.data, body.length, 100) == body.length;
    } else {
        return;
    }

    memset(body.data, 0, sizeof(body.data));
    body.length = 0;
    if(ok && body.op == ManagementData) {
        body.length = furi_stream_buffer_receive(service->output, body.data, sizeof(body.data), 8);
    }
    body.op = ok ? (body.op | 0x80u) : 0xffu;
    memcpy(body.token, in->iv, sizeof(in->iv));
    memcpy(service->last_iv, in->iv, sizeof(in->iv));
    ManagementFrame* out = &service->reply;
    furi_hal_random_fill_buf(out->iv, sizeof(out->iv));
    out->iv[0] |= 0x80;
    if(furi_hal_crypto_gcm_encrypt_and_tag(
           key, out->iv, NULL, 0, (const uint8_t*)&body, out->ciphertext, sizeof(body), out->tag) !=
       FuriHalCryptoGCMStateOk) {
        management_reset(service);
        return;
    }
    service->next++;
    service->issued = now;
    service->pending = true;
    if(!ok) service->valid = false;
}

void ir_management_process(IrManagement* service, IrCentral* central, uint32_t now) {
    if(!service) return;
    if(!ir_central_ready(central) || ir_central_max_write(central) < sizeof(ManagementFrame)) {
        management_reset(service);
        return;
    }
    if(service->session && (atomic_load(&service->abort) || now - service->issued >= RPC_IDLE_MS)) {
        management_reset(service);
    }
    if(service->pending) {
        if(ir_central_write(central, (const uint8_t*)&service->reply, sizeof(service->reply))) {
            service->pending = false;
            if(!service->valid) management_reset(service);
        }
    } else if(!service->session && !atomic_load(&service->closing)) {
        if(!service->valid || now - service->issued >= CHALLENGE_MS) {
            furi_hal_random_fill_buf(service->challenge + 4, 12);
            service->issued = now;
            service->advertised = now - 2000u;
            service->valid = true;
        }
        if(now - service->advertised >= 2000u &&
           ir_central_write(central, service->challenge, sizeof(service->challenge))) {
            service->advertised = now;
        }
    }
}
