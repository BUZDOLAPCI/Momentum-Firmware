#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
upstream_dir=$PWD
output_dir=$PWD/dist
upstream_tag=mntm-012
radio_bin=stm32wb5x_BLE_Stack_full_fw.bin
radio_version=1.20.0
radio_addr=0x080CE000
suffix=busybar-ir
artifact="flipper-z-f7-update-$suffix.tgz"
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN)}
mkdir -p "$output_dir"
lock_dir=$(mktemp -d "$output_dir/.busy-ir-XXXXXXXX")
trap 'rm -rf -- "$lock_dir"' EXIT
git submodule update --init --recursive --jobs "$jobs"
if git submodule status --recursive | grep '^[-+U]'; then
    echo 'Unexpected submodule revisions' >&2
    exit 1
fi

export WORKFLOW_BRANCH_OR_TAG=busybar-ir
unset FBT_NOENV FBT_TOOLCHAIN_VERSION
FBT_NO_SYNC=1 ./fbt --options=fbt_options_ir.py -j"$jobs" \
    TARGET_HW=7 DEBUG=0 COMPACT=1 "DIST_SUFFIX=$suffix" \
    "COPRO_CUBE_VERSION=$radio_version" COPRO_STACK_TYPE=ble_full "COPRO_STACK_BIN=$radio_bin" \
    COPRO_OB_DATA=scripts/ob_custradio.data firmware_dfu updater_dfu

package_name="f7-update-$suffix"
package_dir="$lock_dir/$package_name"
toolchain_dir=${FBT_TOOLCHAIN_PATH:-$upstream_dir}
toolchain_bin="$toolchain_dir/toolchain/current/bin"
radio_path="lib/stm32wb_copro/firmware/$radio_bin"
"$toolchain_bin/python3" scripts/update.py generate \
    -t f7 -v "$upstream_tag-$suffix" -d "$package_dir" \
    --dfu build/f7-firmware-C/firmware.dfu --stage build/f7-updater-C/updater.bin \
    --radio "$radio_path" --radiotype ble_full --radioaddr "$radio_addr" \
    --obdata scripts/ob_custradio.data --stackversion "$radio_version"
tar -czf "$lock_dir/$artifact" -C "$lock_dir" "$package_name"

"$toolchain_bin/python3" - "$package_dir" "$lock_dir/$artifact" \
    "$toolchain_bin/arm-none-eabi-nm" build/f7-firmware-C/firmware.elf \
    "$radio_path" "$radio_version" "$radio_addr" <<'PY'
from pathlib import Path
import subprocess
import sys
import tarfile
import zlib

sys.path.insert(0, "scripts")
from flipper.assets.coprobin import CoproBinary
from flipper.assets.obdata import OptionBytesData

root, archive, nm, elf, radio, version, expected_address = sys.argv[1:]
root = Path(root)
address = int(expected_address, 16)
copro = CoproBinary(radio)
image = copro.img_sig
actual_version = (image.version_major, image.version_minor, image.version_sub)
if actual_version != tuple(map(int, version.split("."))) or copro.get_flash_load_addr() != address:
    raise SystemExit("Full BLE stack metadata differs from the pinned version and address")

symbols = {}
for line in subprocess.check_output([nm, "--defined-only", elf], text=True).splitlines():
    if len(fields := line.split()) == 3:
        value, _, name = fields
        symbols[name] = int(value, 16)

if "ir_bridge_srv" not in symbols:
    raise SystemExit("The main firmware is missing the IR bridge service")

firmware_end = symbols["__free_flash_start__"]
space = address - firmware_end
if space < 0:
    raise SystemExit(f"Main firmware overlaps the BLE stack by {-space} flash bytes")

sram2a_used = symbols["__sram2a_free__"] - symbols["__sram2a_start__"]
if sram2a_used > image.sram2a_1ks * 1024:
    raise SystemExit("The CPU1 mailbox overlaps BLE stack SRAM2A")
if len((root / "updater.bin").read_bytes()) > 128 * 1024:
    raise SystemExit("Update stage exceeds the on-device loader limit")

manifest = dict(
    line.split(": ", 1)
    for line in (root / "update.fuf").read_text().splitlines()
    if ": " in line and not line.startswith("#")
)

def decode_field(key):
    return bytes.fromhex(manifest[key])

if (
    manifest["Target"] != "7"
    or int.from_bytes(decode_field("Radio address"), "little") != address
    or decode_field("Radio version")[:3] != bytes(actual_version)
    or decode_field("Radio version")[-1] != 1
):
    raise SystemExit("Updater manifest does not describe the pinned Full BLE stack")
if manifest["Resources"]:
    raise SystemExit("Updater would replace the installed Momentum SD card resources")
if (root / "radio.bin").read_bytes() != Path(radio).read_bytes():
    raise SystemExit("Updater contains the wrong radio binary")

ob = OptionBytesData("scripts/ob_custradio.data").gen_values().export()
for key, data in (
    ("OB reference", ob.reference),
    ("OB mask", ob.compare_mask),
    ("OB write mask", ob.write_mask),
):
    if decode_field(key) != bytes(data):
        raise SystemExit("Updater option bytes differ from upstream's custom-radio profile")

for item, crc in (("Loader", "Loader CRC"), ("Radio", "Radio CRC")):
    binary = (root / manifest[item]).read_bytes()
    if zlib.crc32(binary) != int.from_bytes(decode_field(crc), "little"):
        raise SystemExit(f"Updater manifest has incorrect CRC for {item}")

with tarfile.open(archive, "r:gz") as package:
    for file in ("update.fuf", "firmware.dfu", "updater.bin", "radio.bin"):
        member = package.extractfile(f"{root.name}/{file}")
        if member is None or member.read() != (root / file).read_bytes():
            raise SystemExit(f"Updater archive differs from the build directory for {file}")

print(f"Verified ST Full BLE {version} at 0x{address:08X}")
print(f"Main firmware leaves {space} bytes before the radio. CPU1 mailbox uses {sram2a_used} SRAM2A bytes.")
PY

(
    cd -- "$lock_dir"
    if command -v sha256sum >/dev/null; then
        sha256sum "$artifact"
    else
        shasum -a 256 "$artifact"
    fi > "$artifact.sha256"
)
mkdir -p dist/f7-C
rm -rf -- "dist/f7-C/$package_name"
mv -- "$package_dir" "dist/f7-C/$package_name"
mv -- "$lock_dir/$artifact" "$lock_dir/$artifact.sha256" "$output_dir/"
printf '\n%s\n' "$output_dir/$artifact" "$output_dir/$artifact.sha256"
