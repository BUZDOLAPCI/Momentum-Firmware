// SPDX-License-Identifier: GPL-3.0-or-later
#include "ir_central.h"
#include "ir_wire.h"

#include <ble/ble.h>
#include <app_common.h>
#include <furi.h>
#include <furi_hal.h>
#include <gap_central_private.h>
#include <stdatomic.h>

#define TAG                         "IrCentral"
#define IR_BLE_NO_LINK              UINT16_MAX
#define IR_BLE_MAX_DATA             237
#define IR_BLE_SCAN_INTERVAL        160 // 100 ms in 0.625 ms units
#define IR_BLE_SCAN_WINDOW          80
#define IR_BLE_CONNECT_INTERVAL_MIN 40 // 50 ms in 1.25 ms units
#define IR_BLE_CONNECT_INTERVAL_MAX 80
#define IR_BLE_RETRY_MS             2000
#define IR_BLE_TIMEOUT_MS           12000
#define IR_BLE_PAIR_TIMEOUT_MS      30000

typedef enum {
    IrBleIdle,
    IrBleScanning,
    IrBleConnecting,
    IrBleSecuring,
    IrBleSavingBond,
    IrBleExchangeMtu,
    IrBleDiscoverService,
    IrBleDiscoverChars,
    IrBleDiscoverDescriptor,
    IrBleSubscribe,
    IrBleReady,
    IrBleWriting,
    IrBleDisconnecting,
} IrBleState;

typedef enum {
    IrBleAdv,
    IrBleConnected,
    IrBleDisconnected,
    IrBlePairing,
    IrBleEncryption,
    IrBleUnexpectedPairing,
    IrBleConnectionParams,
    IrBleMtu,
    IrBleServices,
    IrBleChars,
    IrBleDescriptors,
    IrBleGattError,
    IrBleGattComplete,
    IrBleGattTimeout,
    IrBleNotification,
} IrBleEventType;

typedef struct {
    uint8_t type;
    uint8_t size;
    uint8_t data[253];
} IrBleEvent;

struct IrCentral {
    IrCentralReceive receive;
    void* context;
    FuriMessageQueue* events;
    char name[30];
    uint8_t name_size;
    uint8_t identity[6];
    _Atomic uint32_t reports;
    _Atomic bool scanning;
    _Atomic bool overflow;
    _Atomic uint16_t event_link;
    uint16_t link;
    uint16_t mtu;
    uint16_t service_start;
    uint16_t service_end;
    uint16_t rx;
    uint16_t tx;
    uint16_t tx_end;
    uint16_t tx_cccd;
    uint8_t last_error;
    IrBleState state;
    uint32_t generation;
    bool privacy_ready;
    bool first_bond;
    uint32_t deadline;
    const char* failure;
    IrBleState failure_state;
    uint8_t failure_status;
    uint8_t pairing_reason;
    uint32_t connections;
    uint32_t received;
    uint32_t written;
};

static _Atomic(IrCentral*) ir_central_instance;

static uint16_t ir_ble_le16(const uint8_t* data) {
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static bool ir_ble_uuid_matches(const uint8_t* data, size_t size, uint16_t uuid) {
    static const uint8_t base[] = {
        0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00};
    return (size == 2 && ir_ble_le16(data) == uuid) ||
           (size == 16 && !memcmp(data, base, sizeof(base)) && ir_ble_le16(data + 12) == uuid &&
            !data[14] && !data[15]);
}

static void ir_ble_enter(IrCentral* central, IrBleState state, uint32_t timeout) {
    central->state = state;
    central->deadline = furi_get_tick() + furi_ms_to_ticks(timeout);
}

static void ir_ble_reset(IrCentral* central) {
    atomic_store(&central->scanning, false);
    atomic_store(&central->event_link, IR_BLE_NO_LINK);
    central->link = IR_BLE_NO_LINK;
    central->first_bond = false;
    central->mtu = 23;
    central->service_start = 0;
    central->service_end = 0;
    central->rx = 0;
    central->tx = 0;
    central->tx_end = 0;
    central->tx_cccd = 0;
    central->last_error = 0;
    ir_ble_enter(central, IrBleIdle, IR_BLE_RETRY_MS);
}

static void
    ir_ble_enqueue(IrCentral* central, IrBleEventType type, const void* data, size_t size) {
    IrBleEvent event = {.type = type, .size = size};
    furi_assert(size <= sizeof(event.data));
    if(size) {
        memcpy(event.data, data, size);
    }
    if(furi_message_queue_put(central->events, &event, 0) != FuriStatusOk && type != IrBleAdv) {
        atomic_store(&central->overflow, true);
    }
}

static bool ir_ble_advert_has_target(
    const IrCentral* central,
    const uint8_t* report,
    const uint8_t* data,
    size_t size) {
    bool identity_matches = !memcmp(report + 2, central->identity, sizeof(central->identity));
    bool name_matches = false;
    bool service_matches = false;
    while(size && data[0] && (size_t)data[0] < size) {
        size_t length = data[0];
        const uint8_t* value = &data[2];
        size_t value_length = length - 1;
        switch(data[1]) {
        case AD_TYPE_COMPLETE_LOCAL_NAME:
            name_matches = value_length == central->name_size &&
                           !memcmp(value, central->name, central->name_size);
            break;
        case AD_TYPE_16_BIT_SERV_UUID:
        case AD_TYPE_16_BIT_SERV_UUID_CMPLT_LIST:
            for(size_t offset = 0; offset + 2 <= value_length; offset += 2) {
                if(ir_ble_le16(value + offset) == 0x308A) {
                    service_matches = true;
                }
            }
            break;
        default:
            break;
        }
        data += length + 1;
        size -= length + 1;
    }
    if(report[1] == 0 || report[1] == 2) {
        return identity_matches && (name_matches || service_matches || report[1] == 2);
    }
    // A bonded BUSY Bar advertises under a resolvable private address with
    // service 0x308A and omits the name. The owner thread verifies its IRK.
    return report[1] == 1 && (report[7] & 0xC0) == 0x40 && service_matches;
}

static void ir_ble_report(IrCentral* central, const uint8_t* data, size_t size) {
    if(!size || !atomic_load(&central->scanning)) return;
    uint8_t report_count = data[0];
    atomic_fetch_add(&central->reports, report_count);
    ++data;
    --size;

    for(uint8_t index = 0; index < report_count && size >= 10; ++index) {
        size_t advert_size = data[8];
        if(size < advert_size + 10) break;
        if(ir_ble_advert_has_target(central, data, data + 9, advert_size)) {
            // The address and address type are consecutive in the HCI report.
            ir_ble_enqueue(central, IrBleAdv, data + 1, 7);
        }
        data += advert_size + 10;
        size -= advert_size + 10;
    }
}

static bool ir_ble_le_event(IrCentral* central, const uint8_t* data, size_t size) {
    if(!size) return false;
    switch(data[0]) {
    case HCI_LE_ADVERTISING_REPORT_SUBEVT_CODE:
        ir_ble_report(central, data + 1, size - 1);
        return true;
    case HCI_LE_CONNECTION_COMPLETE_SUBEVT_CODE:
    case HCI_LE_ENHANCED_CONNECTION_COMPLETE_SUBEVT_CODE:
        // Both event formats have the same Status, Connection Handle and Role.
        if(size < 5 || data[4] != 0) return false;
        if(data[1] == 0) atomic_store(&central->event_link, ir_ble_le16(data + 2));
        ir_ble_enqueue(central, IrBleConnected, data + 1, 4);
        return true;
    default:
        return false;
    }
}

static bool ir_ble_vendor_event(IrCentral* central, const uint8_t* data, size_t size) {
    if(size < 4) return false;
    uint16_t code = ir_ble_le16(data);
    data += 2;
    size -= 2;
    uint16_t link = atomic_load(&central->event_link);
    if(link == IR_BLE_NO_LINK || ir_ble_le16(data) != link) return false;

    IrBleEventType type;
    switch(code) {
    case ACI_GAP_PAIRING_COMPLETE_VSEVT_CODE:
        type = IrBlePairing;
        break;
    case ACI_GAP_PASS_KEY_REQ_VSEVT_CODE:
    case ACI_GAP_NUMERIC_COMPARISON_VALUE_VSEVT_CODE:
        type = IrBleUnexpectedPairing;
        break;
    case ACI_L2CAP_CONNECTION_UPDATE_REQ_VSEVT_CODE:
        type = IrBleConnectionParams;
        break;
    case ACI_ATT_EXCHANGE_MTU_RESP_VSEVT_CODE:
        type = IrBleMtu;
        break;
    case ACI_ATT_READ_BY_GROUP_TYPE_RESP_VSEVT_CODE:
        type = IrBleServices;
        break;
    case ACI_ATT_READ_BY_TYPE_RESP_VSEVT_CODE:
        type = IrBleChars;
        break;
    case ACI_ATT_FIND_INFO_RESP_VSEVT_CODE:
        type = IrBleDescriptors;
        break;
    case ACI_GATT_ERROR_RESP_VSEVT_CODE:
        type = IrBleGattError;
        break;
    case ACI_GATT_PROC_COMPLETE_VSEVT_CODE:
        type = IrBleGattComplete;
        break;
    case ACI_GATT_PROC_TIMEOUT_VSEVT_CODE:
        type = IrBleGattTimeout;
        break;
    case ACI_GATT_NOTIFICATION_VSEVT_CODE:
        type = IrBleNotification;
        break;
    default:
        // GAP must not interpret a central event as a peripheral event.
        return code == ACI_GAP_KEYPRESS_NOTIFICATION_VSEVT_CODE ||
               code == ACI_GAP_AUTHORIZATION_REQ_VSEVT_CODE ||
               code == ACI_GAP_ADDR_NOT_RESOLVED_VSEVT_CODE ||
               code == ACI_L2CAP_CONNECTION_UPDATE_RESP_VSEVT_CODE;
    }
    ir_ble_enqueue(central, type, data, size);
    return true;
}

bool flipper_ir_central_on_event(void* packet) {
    IrCentral* central = atomic_load(&ir_central_instance);
    if(!central || !gap_central_generation()) return false;
    const hci_event_pckt* event = (const void*)((const hci_uart_pckt*)packet)->data;
    const uint8_t* data = event->data;
    size_t size = event->plen;

    switch(event->evt) {
    case HCI_LE_META_EVT_CODE:
        return ir_ble_le_event(central, data, size);
    case HCI_VENDOR_SPECIFIC_DEBUG_EVT_CODE:
        return ir_ble_vendor_event(central, data, size);
    case HCI_DISCONNECTION_COMPLETE_EVT_CODE:
    case HCI_ENCRYPTION_CHANGE_EVT_CODE:
    case HCI_ENCRYPTION_KEY_REFRESH_COMPLETE_EVT_CODE:
        if(size < 3 || atomic_load(&central->event_link) == IR_BLE_NO_LINK ||
           ir_ble_le16(data + 1) != atomic_load(&central->event_link)) {
            return false;
        }
        if(event->evt == HCI_DISCONNECTION_COMPLETE_EVT_CODE) {
            ir_ble_enqueue(central, IrBleDisconnected, data, size);
        } else {
            uint8_t encrypted = !data[0] && (size == 3 || data[3] != 0);
            ir_ble_enqueue(central, IrBleEncryption, &encrypted, sizeof(encrypted));
        }
        return true;
    default:
        return false;
    }
}

static void ir_ble_fail(IrCentral* central, const char* reason, uint8_t status) {
    central->failure = reason;
    central->failure_state = central->state;
    central->failure_status = status;
    FURI_LOG_W(TAG, "%s (state %u, status 0x%02x)", reason, central->state, status);
    if(central->state == IrBleScanning) {
        atomic_store(&central->scanning, false);
        aci_gap_terminate_gap_proc(GAP_GENERAL_CONNECTION_ESTABLISHMENT_PROC);
    }
    if(central->state == IrBleConnecting) {
        aci_gap_terminate_gap_proc(GAP_DIRECT_CONNECTION_ESTABLISHMENT_PROC);
        // Keep accepting a connection completion racing with the cancel.
        ir_ble_enter(central, IrBleDisconnecting, IR_BLE_RETRY_MS);
    } else if(central->link != IR_BLE_NO_LINK && central->state != IrBleDisconnecting) {
        aci_gap_terminate(central->link, 0x13);
        ir_ble_enter(central, IrBleDisconnecting, IR_BLE_TIMEOUT_MS);
    } else {
        ir_ble_reset(central);
    }
}

static void ir_ble_start_scan(IrCentral* central) {
    const tBleStatus restore = gap_central_pairing(false);
    if(restore) {
        ir_ble_fail(central, "Restore peripheral authentication", restore);
        return;
    }
    if(!central->privacy_ready && !aci_gap_is_device_bonded(0, central->identity)) {
        const tBleStatus status = gap_central_prepare_peer(central->identity);
        if(status) {
            // A profile may have loaded the peer while restoring its BLE keys.
            uint8_t address[6];
            if(hci_le_read_local_resolvable_address(0, central->identity, address)) {
                ir_ble_fail(central, "Set peer address resolution", status);
                return;
            }
        }
        central->privacy_ready = true;
    }

    // The WB55 Full host owns scanning. GAP transfers its active scan to
    // ACI_GAP_CREATE_CONNECTION when the configured peer is selected.
    atomic_store(&central->scanning, true);
    ir_ble_enter(central, IrBleScanning, IR_BLE_TIMEOUT_MS);
    const tBleStatus start = aci_gap_start_general_connection_establish_proc(
        1, IR_BLE_SCAN_INTERVAL, IR_BLE_SCAN_WINDOW, 2, 0, 1);
    if(start) ir_ble_fail(central, "Start scan", start);
}

static void ir_ble_connect(IrCentral* central, const uint8_t* address) {
    if(address[0] == 1) {
        uint8_t resolved[6];
        if(aci_gap_resolve_private_addr(address + 1, resolved) ||
           memcmp(resolved, central->identity, sizeof(resolved))) {
            return;
        }
    }

    atomic_store(&central->scanning, false);
    // Only the provisioned Bar can trigger the temporary no-input pairing
    // policy. Subsequent links use the saved key under normal GAP settings.
    central->first_bond = aci_gap_is_device_bonded(0, central->identity) != BLE_STATUS_SUCCESS;
    if(central->first_bond) {
        const tBleStatus reserve = gap_central_pairing(true);
        if(reserve) {
            ir_ble_fail(central, "Reserve radio for pairing", reserve);
            return;
        }
    }
    // ACI takes the public identity (type 0), even for a resolved RPA.
    const tBleStatus status = aci_gap_create_connection(
        IR_BLE_SCAN_INTERVAL,
        IR_BLE_SCAN_WINDOW,
        0,
        central->identity,
        2,
        IR_BLE_CONNECT_INTERVAL_MIN,
        IR_BLE_CONNECT_INTERVAL_MAX,
        0,
        400,
        0,
        0);
    if(status) {
        ir_ble_fail(central, "Connect", status);
    } else {
        ir_ble_enter(central, IrBleConnecting, IR_BLE_TIMEOUT_MS);
    }
}

static void ir_ble_connected(IrCentral* central, const uint8_t* data) {
    if(data[0]) {
        ir_ble_reset(central);
        return;
    }

    central->link = ir_ble_le16(data + 1);
    if(central->state != IrBleConnecting) {
        aci_gap_terminate(central->link, 0x13);
        ir_ble_enter(central, IrBleDisconnecting, IR_BLE_TIMEOUT_MS);
        return;
    }

    ++central->connections;
    FURI_LOG_I(TAG, "Connected to BUSY Bar");
    ir_ble_enter(central, IrBleSecuring, IR_BLE_PAIR_TIMEOUT_MS);
    const bool bonded = !aci_gap_is_device_bonded(0, central->identity);
    const tBleStatus status = aci_gap_send_pairing_req(central->link, 0);
    if(status && !bonded) {
        ir_ble_fail(central, "Pair BUSY Bar", status);
    }
}

static void ir_ble_exchange_mtu(IrCentral* central) {
    if(central->state != IrBleSecuring) return;
    ir_ble_enter(central, IrBleExchangeMtu, IR_BLE_TIMEOUT_MS);
    const tBleStatus status = aci_gatt_exchange_config(central->link);
    if(status) ir_ble_fail(central, "Request ATT MTU", status);
}

static void ir_ble_save_services(IrCentral* central, const uint8_t* data, size_t size) {
    if(central->state != IrBleDiscoverService || size < 4) return;
    const size_t entry_size = data[2];
    if((entry_size != 6 && entry_size != 20)) return;
    size_t list_size = data[3];
    if(list_size % entry_size == 1) --list_size;
    if(list_size > size - 4 || list_size % entry_size != 0) return;
    data += 4;

    for(size_t offset = 0; offset + entry_size <= list_size; offset += entry_size) {
        const uint8_t* entry = data + offset;
        if(ir_ble_uuid_matches(entry + 4, entry_size - 4, 0xFFE0)) {
            central->service_start = ir_ble_le16(entry);
            central->service_end = ir_ble_le16(entry + 2);
        }
    }
}

static void ir_ble_save_chars(IrCentral* central, const uint8_t* data, size_t size) {
    if(central->state != IrBleDiscoverChars || size < 4) return;
    const size_t entry_size = data[2];
    if((entry_size != 7 && entry_size != 21)) return;
    size_t list_size = data[3];
    if(list_size % entry_size == 1) --list_size;
    if(list_size > size - 4 || list_size % entry_size != 0) return;
    data += 4;

    for(size_t offset = 0; offset + entry_size <= list_size; offset += entry_size) {
        const uint8_t* entry = data + offset;
        const uint16_t declaration = ir_ble_le16(entry);
        const uint8_t properties = entry[2];
        const uint16_t value = ir_ble_le16(entry + 3);
        if(central->tx && declaration > central->tx && central->tx_end >= declaration) {
            central->tx_end = declaration - 1;
        }
        if(ir_ble_uuid_matches(entry + 5, entry_size - 5, 0xFFE1) &&
           (properties & CHAR_PROP_NOTIFY)) {
            central->tx = value;
            central->tx_end = central->service_end;
        } else if(
            ir_ble_uuid_matches(entry + 5, entry_size - 5, 0xFFE2) &&
            (properties & CHAR_PROP_WRITE)) {
            central->rx = value;
        }
    }
}

static void ir_ble_save_descriptors(IrCentral* central, const uint8_t* data, size_t size) {
    if(central->state != IrBleDiscoverDescriptor || size < 4) return;
    const uint8_t format = data[2];
    if(format != 1) return;
    size_t list_size = data[3];
    if(list_size % 4 == 1) --list_size;
    if(list_size > size - 4 || list_size % 4 != 0) return;
    data += 4;

    for(size_t offset = 0; offset + 4 <= list_size; offset += 4) {
        if(ir_ble_le16(data + offset + 2) == 0x2902) {
            central->tx_cccd = ir_ble_le16(data + offset);
        }
    }
}

static void ir_ble_next_gatt(IrCentral* central, uint8_t result) {
    const uint8_t not_found = 0x0A;
    const bool discovery = central->state == IrBleDiscoverService ||
                           central->state == IrBleDiscoverChars ||
                           central->state == IrBleDiscoverDescriptor;
    const uint8_t error = central->last_error;
    central->last_error = 0;
    if((error && !(discovery && error == not_found)) ||
       (result && !(discovery && (error == not_found || result == not_found)))) {
        ir_ble_fail(central, "GATT procedure", error ? error : result);
        return;
    }

    tBleStatus status = BLE_STATUS_SUCCESS;
    switch(central->state) {
    case IrBleExchangeMtu:
        if(central->mtu < sizeof(IrFrame) + 3) {
            FURI_LOG_E(TAG, "Insufficient ATT MTU: %u", central->mtu);
            ir_ble_fail(central, "ATT MTU too small", 0);
            return;
        }
        ir_ble_enter(central, IrBleDiscoverService, IR_BLE_TIMEOUT_MS);
        status = aci_gatt_disc_all_primary_services(central->link);
        break;
    case IrBleDiscoverService:
        if(!central->service_start || central->service_end <= central->service_start) {
            ir_ble_fail(central, "HM-10 service missing", 0);
            return;
        }
        ir_ble_enter(central, IrBleDiscoverChars, IR_BLE_TIMEOUT_MS);
        status = aci_gatt_disc_all_char_of_service(
            central->link, central->service_start, central->service_end);
        break;
    case IrBleDiscoverChars:
        if(!central->rx || !central->tx || central->tx_end <= central->tx) {
            ir_ble_fail(central, "HM-10 characteristics missing", 0);
            return;
        }
        ir_ble_enter(central, IrBleDiscoverDescriptor, IR_BLE_TIMEOUT_MS);
        status = aci_gatt_disc_all_char_desc(central->link, central->tx, central->tx_end);
        break;
    case IrBleDiscoverDescriptor: {
        if(!central->tx_cccd) {
            ir_ble_fail(central, "HM-10 notification descriptor missing", 0);
            return;
        }
        const uint8_t notify[] = {1, 0};
        ir_ble_enter(central, IrBleSubscribe, IR_BLE_TIMEOUT_MS);
        status = aci_gatt_write_char_desc(central->link, central->tx_cccd, sizeof(notify), notify);
        break;
    }
    case IrBleSubscribe:
        FURI_LOG_I(TAG, "BUSY Bar available, ATT MTU %u", central->mtu);
        central->state = IrBleReady;
        break;
    case IrBleWriting:
        ++central->written;
        central->state = IrBleReady;
        break;
    default:
        break;
    }

    if(status) ir_ble_fail(central, "Start GATT procedure", status);
}

static void ir_ble_event(IrCentral* central, const IrBleEvent* event) {
    const uint8_t* data = event->data;
    switch(event->type) {
    case IrBleAdv:
        if(central->state == IrBleScanning) ir_ble_connect(central, data);
        break;
    case IrBleConnected:
        ir_ble_connected(central, data);
        break;
    case IrBleDisconnected:
        FURI_LOG_I(TAG, "Disconnected from BUSY Bar");
        ir_ble_reset(central);
        break;
    case IrBlePairing:
        if(central->state == IrBleSecuring && event->size >= 4) {
            if(data[2]) {
                central->pairing_reason = data[3];
                FURI_LOG_W(TAG, "Pairing reason 0x%02x", data[3]);
                ir_ble_fail(central, "Pairing failed", data[2]);
            } else if(central->first_bond) {
                // Both controllers need time to persist keys. Reconnect once
                // under normal authentication before accepting any IR work.
                ir_ble_enter(central, IrBleSavingBond, 1800);
            } else {
                ir_ble_exchange_mtu(central);
            }
        }
        break;
    case IrBleEncryption:
        // Existing bonds can be encrypted without another pairing-complete event.
        if(data[0] && !central->first_bond && central->state == IrBleSecuring &&
           !aci_gap_is_device_bonded(0, central->identity)) {
            ir_ble_exchange_mtu(central);
        }
        break;
    case IrBleUnexpectedPairing:
        ir_ble_fail(central, "Unexpected passkey or confirmation request", 0);
        break;
    case IrBleConnectionParams:
        if(event->size >= 13) {
            const uint16_t minimum = ir_ble_le16(data + 5);
            const uint16_t maximum = ir_ble_le16(data + 7);
            aci_l2cap_connection_parameter_update_resp(
                central->link,
                minimum,
                maximum,
                ir_ble_le16(data + 9),
                ir_ble_le16(data + 11),
                0,
                0,
                data[2],
                minimum >= 24);
        }
        break;
    case IrBleMtu:
        if(central->state == IrBleExchangeMtu && event->size >= 4) {
            const uint16_t mtu = ir_ble_le16(data + 2);
            if(mtu >= 23) central->mtu = mtu;
        }
        break;
    case IrBleServices:
        ir_ble_save_services(central, data, event->size);
        break;
    case IrBleChars:
        ir_ble_save_chars(central, data, event->size);
        break;
    case IrBleDescriptors:
        ir_ble_save_descriptors(central, data, event->size);
        break;
    case IrBleGattError:
        if(event->size >= 6) central->last_error = data[5];
        break;
    case IrBleGattComplete:
        if(event->size >= 3) ir_ble_next_gatt(central, data[2]);
        break;
    case IrBleGattTimeout:
        ir_ble_fail(central, "GATT timed out", 0);
        break;
    case IrBleNotification:
        break;
    }
}

IrCentral* ir_central_alloc(
    const char* bar_name,
    const uint8_t address[6],
    IrCentralReceive receive,
    void* context) {
    IrCentral* central = calloc(1, sizeof(IrCentral));
    central->receive = receive;
    central->context = context;
    central->events = furi_message_queue_alloc(8, sizeof(IrBleEvent));
    for(size_t index = 0; index < sizeof(central->identity); ++index) {
        central->identity[index] = address[sizeof(central->identity) - 1 - index];
    }
    snprintf(central->name, sizeof(central->name), "%s", bar_name);
    central->name_size = strlen(central->name);
    atomic_init(&central->reports, 0);
    atomic_init(&central->scanning, false);
    atomic_init(&central->overflow, false);
    atomic_init(&central->event_link, IR_BLE_NO_LINK);
    ir_ble_reset(central);
    atomic_store(&ir_central_instance, central);
    return central;
}

void ir_central_process(IrCentral* central) {
    IrBleEvent event;
    bool receive = false;

    furi_hal_bt_lock_core2();
    const uint32_t generation = gap_central_generation();
    if(central->generation != generation) {
        central->generation = generation;
        central->privacy_ready = false;
        ir_ble_reset(central);
        furi_message_queue_reset(central->events);
        FURI_LOG_I(TAG, "BLE central stack %s", generation ? "ready" : "stopped");
    }
    if(generation) {
        if(atomic_exchange(&central->overflow, false)) {
            ir_ble_fail(central, "BLE event queue full", 0);
            furi_message_queue_reset(central->events);
        }

        // Keep servicing control events, but yield to the application for every IR frame.
        for(size_t count = 0; count < 8; ++count) {
            if(furi_message_queue_get(central->events, &event, 0) != FuriStatusOk) break;
            if(event.type == IrBleNotification) {
                if(event.size >= 5 && ir_ble_le16(event.data) == central->link &&
                   ir_ble_le16(event.data + 2) == central->tx && event.data[4] <= event.size - 5) {
                    receive = true;
                    break;
                }
            } else {
                ir_ble_event(central, &event);
            }
        }

        if(!receive && central->state != IrBleReady &&
           ((int32_t)(furi_get_tick() - central->deadline) >= 0)) {
            if(central->state == IrBleIdle) {
                ir_ble_start_scan(central);
            } else if(central->state == IrBleSavingBond) {
                aci_gap_terminate(central->link, 0x13);
                ir_ble_enter(central, IrBleDisconnecting, IR_BLE_TIMEOUT_MS);
            } else if(central->state == IrBleScanning) {
                atomic_store(&central->scanning, false);
                aci_gap_terminate_gap_proc(GAP_GENERAL_CONNECTION_ESTABLISHMENT_PROC);
                ir_ble_reset(central);
            } else {
                ir_ble_fail(central, "BLE operation timed out", 0);
            }
        }
    }
    furi_hal_bt_unlock_core2();

    if(receive) {
        ++central->received;
        central->receive(central->context, event.data + 5, event.data[4]);
    }
}

bool ir_central_ready(const IrCentral* central) {
    return (central->state == IrBleReady || central->state == IrBleWriting) &&
           central->generation == gap_central_generation();
}

size_t ir_central_max_write(const IrCentral* central) {
    if(central->link == IR_BLE_NO_LINK || central->generation != gap_central_generation()) {
        return 0;
    }
    return MIN(central->mtu - 3, IR_BLE_MAX_DATA);
}

bool ir_central_write(IrCentral* central, const uint8_t* data, size_t size) {
    bool sent = false;
    furi_hal_bt_lock_core2();
    if(central->state == IrBleReady && size && size <= ir_central_max_write(central)) {
        const tBleStatus status =
            aci_gatt_write_char_value(central->link, central->rx, size, data);
        if(status) {
            ir_ble_fail(central, "Write HM-10", status);
        } else {
            ir_ble_enter(central, IrBleWriting, IR_BLE_TIMEOUT_MS);
            sent = true;
        }
    }
    furi_hal_bt_unlock_core2();
    return sent;
}

void ir_central_status(const IrCentral* central, char* buffer, size_t size) {
    static const char* const names[] = {
        [IrBleIdle] = "idle",
        [IrBleScanning] = "scanning",
        [IrBleConnecting] = "connecting",
        [IrBleSecuring] = "pairing",
        [IrBleSavingBond] = "saving bond",
        [IrBleExchangeMtu] = "exchanging MTU",
        [IrBleDiscoverService] = "discovering service",
        [IrBleDiscoverChars] = "discovering characteristics",
        [IrBleDiscoverDescriptor] = "discovering notification descriptor",
        [IrBleSubscribe] = "subscribing",
        [IrBleReady] = "ready",
        [IrBleWriting] = "ready",
        [IrBleDisconnecting] = "disconnecting",
    };
    snprintf(
        buffer,
        size,
        "BLE central: %s\nATT MTU: %u\nReports: %lu\nConnections: %lu\nReceived: %lu\nWrites: %lu\n"
        "Last failure: %s (%s, 0x%02x)\nPairing failure reason: 0x%02x\n",
        central->generation ? names[central->state] : "stack unavailable",
        central->mtu,
        (unsigned long)atomic_load(&central->reports),
        (unsigned long)central->connections,
        (unsigned long)central->received,
        (unsigned long)central->written,
        central->failure ? central->failure : "none",
        names[central->failure_state],
        central->failure_status,
        central->pairing_reason);
}
