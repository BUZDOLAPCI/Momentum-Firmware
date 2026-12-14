// SPDX-License-Identifier: GPL-3.0-or-later
#include "ir_local.h"

#include <furi.h>
#include <furi_hal_infrared.h>
#include <infrared_signal.h>
#include <infrared_transmit.h>
#include <loader/loader.h>
#include <storage/storage.h>

#include <math.h>
#include <string.h>

#define IR_LOCAL_FOLDER          EXT_PATH("infrared")
#define IR_LOCAL_EXTENSION       ".ir"
#define IR_LOCAL_MAX_REMOTE_SIZE (255 - sizeof(IR_LOCAL_EXTENSION) + 1)
#define IR_LOCAL_RAW_LIMIT_US    (2 * 1000 * 1000 - INFRARED_RAW_TX_TIMING_DELAY_US)

static bool ir_local_remote_valid(const char* name) {
    if(!name || !name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return false;
    }

    for(size_t index = 0; name[index]; ++index) {
        const unsigned char byte = (unsigned char)name[index];
        if(index == IR_LOCAL_MAX_REMOTE_SIZE || byte < ' ' || byte == 0x7f ||
           strchr("/\\:\"<>|?*", byte)) {
            return false;
        }
    }

    return true;
}

static bool ir_local_signal_valid(const InfraredSignal* signal) {
    if(!infrared_signal_is_valid(signal)) {
        return false;
    }

    if(infrared_signal_is_raw(signal)) {
        const InfraredRawSignal* raw = infrared_signal_get_raw_signal(signal);
        if(!isfinite(raw->duty_cycle)) {
            return false;
        }

        // Bound time spent waiting for the DMA transmitter, including the initial gap.
        uint32_t remaining_us = IR_LOCAL_RAW_LIMIT_US;
        for(size_t index = 0; index < raw->timings_size; ++index) {
            uint32_t timing = raw->timings[index];
            if(timing == 0 || timing > remaining_us) {
                return false;
            }
            remaining_us -= timing;
        }
    }

    return true;
}

static IrLocalResult
    ir_local_read_signal(const char* remote, const char* button, InfraredSignal* signal) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    FuriString* path =
        furi_string_alloc_printf("%s/%s%s", IR_LOCAL_FOLDER, remote, IR_LOCAL_EXTENSION);
    const char* filename = furi_string_get_cstr(path);
    FlipperFormat* file = flipper_format_buffered_file_alloc(storage);
    FuriString* value = furi_string_alloc();
    IrLocalResult result = IrLocalFailed;

    do {
        FileInfo info;
        FS_Error status = storage_common_stat(storage, filename, &info);
        if(status == FSE_NOT_EXIST || (status == FSE_OK && (info.flags & FSF_DIRECTORY))) {
            result = IrLocalRemoteMissing;
            break;
        }
        if(status != FSE_OK || !flipper_format_buffered_file_open_existing(file, filename)) {
            break;
        }

        uint32_t version;
        if(!flipper_format_read_header(file, value, &version) || version != 1 ||
           !furi_string_equal(value, "IR signals file")) {
            break;
        }

        result = IrLocalButtonMissing;
        while(infrared_signal_read_name(file, value) == InfraredErrorCodeNone) {
            if(furi_string_equal(value, button)) {
                // A missing field must fail instead of reading it from the next button.
                flipper_format_set_strict_mode(file, true);
                result = infrared_signal_read_body(signal, file) == InfraredErrorCodeNone &&
                                 ir_local_signal_valid(signal) ?
                             IrLocalOk :
                             IrLocalFailed;
                break;
            }
        }
    } while(false);

    furi_string_free(value);
    flipper_format_free(file);
    furi_string_free(path);
    furi_record_close(RECORD_STORAGE);
    return result;
}

static IrLocalResult ir_local_transmit(const InfraredSignal* signal) {
    Loader* loader = furi_record_open(RECORD_LOADER);
    IrLocalResult result = IrLocalBusy;

    // The launcher and the stock IR shell command share this lock.
    if(loader_lock(loader)) {
        if(!furi_hal_infrared_is_busy()) {
            furi_hal_infrared_set_tx_output(FuriHalInfraredTxPinInternal);
            if(infrared_signal_is_raw(signal)) {
                infrared_signal_transmit(signal);
            } else {
                const InfraredMessage* saved = infrared_signal_get_message(signal);
                const InfraredMessage message = {
                    .protocol = saved->protocol,
                    .address = saved->address,
                    .command = saved->command,
                    .repeat = false,
                };
                infrared_send(&message, 1);
            }
            furi_hal_infrared_async_tx_set_data_isr_callback(NULL, NULL);
            result = IrLocalOk;
        }
        loader_unlock(loader);
    }

    furi_record_close(RECORD_LOADER);
    return result;
}

uint8_t ir_local_send(const char* remote, const char* button, bool check_only) {
    if(!ir_local_remote_valid(remote) || !button || !button[0]) {
        return IrLocalBadArguments;
    }

    InfraredSignal* signal = infrared_signal_alloc();
    IrLocalResult result = ir_local_read_signal(remote, button, signal);

    if(result == IrLocalOk && !check_only) {
        result = ir_local_transmit(signal);
    }

    infrared_signal_free(signal);
    return result;
}
