# BUSY Bar IR on Momentum mntm-012

This branch adds a headless infrared service for a Flipper Zero with the
mntm-012 SD card resources. It uses ST Full BLE 1.20.0 for the central role,
and keeps Momentum's existing peripheral profile for desktop connections.
The main build uses size optimization, selective link-time optimization and
omits debug and trace log messages to fit the 1 MiB target. Application data
and the matching SD card resources stay in place.

## Build and test

Use the repository's normal build prerequisites. From this checkout run

```sh
./scripts/build-busy-ir.sh
(cd dist && sha256sum -c flipper-z-f7-update-busybar-ir.tgz.sha256)
cc -std=c17 -Wall -Wextra -Werror -Iapplications/services/ir_bridge \
  scripts/tests/ir_receiver.c -o build/ir-receiver-test
build/ir-receiver-test
```

This creates a firmware and radio update for the F7 with no replacement SD
assets. Back up the device and keep the original mntm-012 archive for recovery.
Use the archive in `dist/` with qFlipper or use the on-device updater.

## Provision

The service waits for `/ext/apps_data/busy_ir/link.bin`. It must contain
exactly 52 bytes, consisting of a private random 16-byte key shared with the
Bar, its 6-byte public Bluetooth address in display order, and its UTF-8 name
padded to 30 bytes with zeroes. Keep this file private. The matching BUSY Bar
firmware must expose the authenticated IR endpoints and reserve its HM-10 BLE
channel. Allow the Bar to pair with the Flipper and leave Bluetooth enabled.

Commands select a saved remote under `/ext/infrared/` by basename and an exact
button name. Use the bridge's check operation to validate the signal without
transmitting. The service runs when the Flipper boots normally, and retries
lost connections. Keep it powered for unattended use. A limited diagnostic
snapshot appears in `/ext/apps_data/busy_ir/status.txt`. Remove `link.bin` and
restart the Flipper to disable automatic connections.
