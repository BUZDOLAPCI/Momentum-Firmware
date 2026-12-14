// SPDX-License-Identifier: GPL-3.0-or-later
#include "ir_central.h"
#include "ir_local.h"
#include "ir_management.h"
#include "ir_receive.h"
#include "ir_status.h"
#include <furi.h>
#include <furi_hal.h>
#include <bt/bt_service/bt.h>
#include <storage/storage.h>

#define IR_CONFIG EXT_PATH("apps_data/busy_ir/link.bin")

typedef struct {
    IrKey key;
    uint8_t address[6];
    char name[30];
} IrConfig;

_Static_assert(sizeof(IrConfig) == 52, "invalid config layout");

typedef struct {
    IrConfig config;
    IrReceiver receiver;
    IrManagement* management;
} IrBridge;

static bool ir_load(IrConfig* config) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool ok = storage_file_open(file, IR_CONFIG, FSAM_READ, FSOM_OPEN_EXISTING) &&
              storage_file_size(file) == sizeof(*config) &&
              storage_file_read(file, config, sizeof(*config)) == sizeof(*config) &&
              config->name[0] && config->name[sizeof(config->name) - 1] == 0;
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static void ir_receive(void* context, const uint8_t* bytes, size_t size) {
    IrBridge* bridge = context;
    if(size > sizeof(IrFrame)) {
        ir_management_accept(bridge->management, bytes, size);
        return;
    }
    ir_receiver_accept(
        &bridge->receiver, &bridge->config.key, bytes, size, furi_get_tick(), ir_local_send);
}

static void ir_heartbeat(IrBridge* bridge, IrCentral* central, uint32_t now) {
    IrFrame hello = {
        .opcode = IrHello,
        .id = bridge->receiver.id,
        .result = bridge->receiver.result,
    };
    furi_hal_random_fill_buf((uint8_t*)&hello.ticket, sizeof(hello.ticket));
    size_t size = ir_seal(&hello, &bridge->config.key);
    if(ir_central_write(central, (const uint8_t*)&hello, size)) {
        ir_receiver_heartbeat_sent(&bridge->receiver, hello.ticket, now);
    }
}

int32_t ir_bridge_srv(void* context) {
    UNUSED(context);
    if(!furi_hal_is_normal_boot()) {
        furi_thread_suspend(furi_thread_get_current_id());
    }
    furi_record_open(RECORD_BT);
    IrBridge bridge = {0};
    while(!ir_load(&bridge.config))
        furi_delay_ms(5000);
    furi_delay_ms(3000);
    IrCentral* central =
        ir_central_alloc(bridge.config.name, bridge.config.address, ir_receive, &bridge);
    if(!central) {
        FURI_LOG_E("BusyIR", "BLE central unavailable");
        furi_thread_suspend(furi_thread_get_current_id());
    }
    bridge.management = ir_management_alloc();
    IrStatusLogger logger = {0};
    for(;;) {
        ir_central_process(central);
        uint32_t now = furi_get_tick();
        ir_status_write(&logger, central, now);
        if(!ir_central_ready(central)) {
            ir_receiver_offline(&bridge.receiver);
        } else if(ir_receiver_heartbeat_due(&bridge.receiver, now)) {
            ir_heartbeat(&bridge, central, now);
        }
        ir_management_process(bridge.management, central, now);
        furi_delay_ms(25);
    }
}
