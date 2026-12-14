# BUSY Bar IR on Momentum mntm-012

This branch adds a headless infrared service for a Flipper Zero with the
mntm-012 SD card resources. It uses ST Full BLE 1.20.0 for the central role,
and keeps Momentum's existing peripheral profile for desktop connections.
The main build uses size optimization, selective link-time optimization and
omits debug and trace logs plus informational logs in static libraries to fit
the 1 MiB target. Application data and the matching SD card resources stay
in place.

**Do not install an older combined update.** A stock mntm-012 image extends
into the space the Full radio stack needs. The on-device updater changes the
radio first and reboots into the old application between stages. That can
prevent the device from booting. Build both stages from the current revision.

## Build and test

Use the repository's normal build prerequisites. From this checkout run

```sh
./scripts/build-busy-ir.sh
(cd dist && sha256sum -c *busybar*01*.tgz.sha256 *busybar*02*.tgz.sha256)
cc -std=c17 -Wall -Wextra -Werror -Iapplications/services/ir_bridge \
  scripts/tests/ir_receiver.c -o build/ir-receiver-test
build/ir-receiver-test
```

The build checks the F7 application and RAM updater vector tables, the
application marker and the flash boundary. It packages two separate updates
without replacing SD resources. Back up the device
and keep the stock mntm-012 archive for recovery.

1. Install stage 01 on the F7 with the existing Light radio and wait for the
   Flipper to return to the desktop. Confirm the new compact firmware is
   running before continuing. On a configured device, look for a fresh
   `/ext/apps_data/busy_ir/status.txt` with `BLE central: stack unavailable`.
2. Install stage 02 only after that successful boot. It installs the Full BLE
   radio. The updater checks the compact build marker and its end address
   before changing the radio. Wait for all restarts to complete.

If the device already runs Full BLE 1.20.0, use only stage 01 when updating
the application. A new stage 02 package will refuse a stock main image.
The marker check cannot confirm a successful boot, so still check the device
after stage 01.

A failed transition can require [USB DFU recovery](https://docs.flipper.net/zero/basics/firmware-update/firmware-recovery).
A stock mntm-012 main image will not fit alongside the Full radio. For rollback
use the original Momentum update with its Light radio from a working compact
build. Remove any obsolete combined update packages before trying again.

## Provision

The service waits for `/ext/apps_data/busy_ir/link.bin`. It must contain
exactly 52 bytes, consisting of a private random 16-byte key shared with the
Bar, its 6-byte public Bluetooth address in display order, and its UTF-8 name
padded to 30 bytes with zeroes. Keep this file private. The matching BUSY Bar
firmware must expose the authenticated IR endpoints and reserve its HM-10 BLE
channel. Allow the Bar to pair with the Flipper and leave Bluetooth enabled.

The Bar cannot enter a passkey. For the first bond the Flipper temporarily
stops accepting incoming connections and pairs with the configured Bar
using Bluetooth Just Works. It then disconnects, restores the peripheral
profile and reconnects using the saved bond. Keep the PC disconnected during
initial pairing. Subsequent boots reuse the bond. The shared link key
authenticates bridge messages independently of Bluetooth.

Commands select a saved remote under `/ext/infrared/` by basename and an exact
button name. Use the bridge's check operation to validate the signal without
transmitting. The service runs when the Flipper boots normally, and retries
lost connections. Keep it powered for unattended use. A limited diagnostic
snapshot appears in `/ext/apps_data/busy_ir/status.txt`. Remove `link.bin` and
restart the Flipper to disable automatic connections.

## Optional management over the Bar

The IR service can also relay a limited set of Flipper RPC calls. It requires a
separate random 32-byte key in `/ext/apps_data/busy_ir/management.key` and the
same private file on the management computer. Provision this key over USB.
Leave it off the Bar and out of Home Assistant. Remove it from the Flipper and
restart to disable management without changing IR.

The relay uses AES-256-GCM in both directions. The Flipper advertises a fresh
challenge at session start. Requests carry that challenge and a sequence
number. Replies are bound to an individual request nonce. The service caches
the last reply for retries. Sessions expire after 40 seconds without activity.

The RPC owner follows Momentum's Bluetooth lock policy and accepts only device
information, power, ping, protocol version, selected external SD operations,
update preparation and normal or update reboots. It denies internal storage,
the bridge configuration directory, recursive deletion, DFU, and application
control. A key holder can replace apps and firmware. Treat the key and any
backups as private and install only trusted files. Use the matching management
client to validate the compact stage 01 archive before any remote update.
Keep USB recovery available for changes to firmware.

For interrupted firmware uploads only, the first chunk of a new RPC write
stream may set the file size field to the existing byte count. The client
compares the hash of the partial file with the same prefix of the verified
archive member first. The Flipper accepts a nonzero offset only on a temporary
stage file in the corresponding update directory, opens the file without
truncating it, and requires an exact length match before appending. Other RPC
owners retain the usual write behavior.
