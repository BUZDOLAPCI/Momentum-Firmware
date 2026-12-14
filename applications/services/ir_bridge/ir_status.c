// SPDX-License-Identifier: GPL-3.0-or-later
#include "ir_status.h"

#include <furi.h>
#include <storage/storage.h>

#define IR_STATUS_PATH        EXT_PATH("apps_data/busy_ir/status.txt")
#define IR_STATUS_INTERVAL_MS 15000
#define IR_STATUS_MAX_WRITES  24

void ir_status_write(IrStatusLogger* logger, const IrCentral* central, uint32_t now) {
    if(logger->writes >= IR_STATUS_MAX_WRITES ||
       (logger->writes && now - logger->last_update < furi_ms_to_ticks(IR_STATUS_INTERVAL_MS))) {
        return;
    }

    char buffer[256];
    ir_central_status(central, buffer, sizeof(buffer));
    uint32_t hash = 2166136261U;
    size_t size = strlen(buffer);
    for(size_t index = 0; index < size; ++index) {
        hash = (hash ^ (uint8_t)buffer[index]) * 16777619U;
    }
    if(logger->writes && logger->snapshot_hash == hash) return;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, IR_STATUS_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_write(file, buffer, size);
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);

    logger->last_update = now;
    logger->snapshot_hash = hash;
    ++logger->writes;
}
