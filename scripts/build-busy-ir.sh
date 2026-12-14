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

# Momentum's updater installs the radio first and FUS can restart the MCU.
# Install the compact main firmware and verify it boots in a separate update.
main_package="f7-update-$suffix-01-main-only"
radio_package="f7-update-$suffix-02-full-ble-after-01"
main_artifact="flipper-z-$main_package.tgz"
radio_artifact="flipper-z-$radio_package.tgz"
main_dir="$lock_dir/$main_package"
radio_dir="$lock_dir/$radio_package"
toolchain_dir=${FBT_TOOLCHAIN_PATH:-$upstream_dir}
toolchain_bin="$toolchain_dir/toolchain/current/bin"
radio_path="lib/stm32wb_copro/firmware/$radio_bin"
main_dfu=build/f7-firmware-C/firmware.dfu
updater=build/f7-updater-C/updater.bin

"$toolchain_bin/python3" scripts/update.py generate \
    -t f7 -v "01 $upstream_tag $suffix main only" -d "$main_dir" \
    --stage "$updater" --dfu "$main_dfu"
"$toolchain_bin/python3" scripts/update.py generate \
    -t f7 -v "02 $upstream_tag Full BLE after 01" -d "$radio_dir" \
    --stage "$updater" --radio "$radio_path" --radiotype ble_full --radioaddr "$radio_addr" \
    --obdata scripts/ob_custradio.data --stackversion "$radio_version"

tar -czf "$lock_dir/$main_artifact" -C "$lock_dir" "$main_package"
tar -czf "$lock_dir/$radio_artifact" -C "$lock_dir" "$radio_package"

"$toolchain_bin/python3" - "$main_dir" "$lock_dir/$main_artifact" \
    "$radio_dir" "$lock_dir/$radio_artifact" "$toolchain_bin/arm-none-eabi-nm" \
    "${main_dfu%.dfu}.elf" "${updater%.bin}.elf" "$radio_path" "$radio_version" "$radio_addr" <<'PY'
from pathlib import Path
import re
import struct
import subprocess
import sys
import tarfile
import zlib

sys.path.insert(0, "scripts")
from flipper.assets.coprobin import CoproBinary
from flipper.assets.obdata import OptionBytesData

main, main_archive, radio_dir, radio_archive, nm, elf, updater, radio, version, expected_address = sys.argv[1:]
main = Path(main)
radio_dir = Path(radio_dir)
address = int(expected_address, 16)
copro = CoproBinary(radio)
image = copro.img_sig
actual_version = (image.version_major, image.version_minor, image.version_sub)
if actual_version != tuple(map(int, version.split("."))) or copro.get_flash_load_addr() != address:
    raise SystemExit("Full BLE stack metadata differs from the pinned version and address")

def symbols_for(elf_path):
    symbols = {}
    for line in subprocess.check_output([nm, "--defined-only", elf_path], text=True).splitlines():
        if len(fields := line.split()) == 3:
            value, _, name = fields
            symbols[name] = int(value, 16)
    return symbols

symbols = symbols_for(elf)
if "ir_bridge_srv" not in symbols:
    raise SystemExit("The main firmware is missing the IR bridge service")

# Validate actual program payloads and Cortex-M startup vectors as well as file integrity.
dfu = (main / "firmware.dfu").read_bytes()
if (
    len(dfu) < 309 + 316
    or dfu[:6] != b"DfuSe\x01"
    or dfu[10:17] != b"\x01Target"
    or struct.unpack_from("<I", dfu, 281)[0] != 1
    or dfu[-8:-5] != b"UFD"
    or (zlib.crc32(dfu[:-4]) ^ 0xFFFFFFFF) != int.from_bytes(dfu[-4:], "little")
):
    raise SystemExit("Corrupt or unexpected firmware DFU")
base, length = struct.unpack_from("<II", dfu, 285)
payload = dfu[293:-16]
if base != 0x08000000 or length != len(payload) or base + length > address:
    raise SystemExit("Invalid firmware DFU flash range")
if payload != Path(elf).with_suffix(".bin").read_bytes():
    raise SystemExit("DFU differs from linked firmware binary")

startup = Path("targets/f7/src/stm32wb55_startup.c").read_text()
table = startup.split("reset_vector[] = {", 1)[1].split("};", 1)[0]
handlers = re.findall(r"^\s*(\w+),", table, re.MULTILINE)

def verify_vectors(binary, vector_symbols, load_address, label):
    if len(binary) < 316:
        raise SystemExit(f"Truncated {label} image")
    vectors = struct.unpack_from("<79I", binary)
    if (
        len(handlers) != 78
        or vector_symbols.get("reset_vector") != load_address
        or vectors[0] != 0x20030000
        or vectors[0] != vector_symbols.get("_stack_end")
    ):
        raise SystemExit(f"Missing STM32WB55 reset vector or invalid main stack in {label}")
    for slot, name in enumerate(handlers, 1):
        pc = vectors[slot]
        if name == "NULL":
            if pc:
                raise SystemExit(f"Nonzero reserved vector {slot} in {label}")
        elif pc != (vector_symbols[name] | 1) or not (
            load_address + 316 <= (pc & ~1) < load_address + len(binary)
        ):
            raise SystemExit(f"Invalid vector for {name} in {label}")
    for name in (
        "Reset_Handler", "HardFault_Handler", "PendSV_Handler", "SVC_Handler", "SysTick_Handler",
        "IPCC_C1_RX_IRQHandler", "IPCC_C1_TX_IRQHandler", "USB_LP_IRQHandler",
    ):
        if vector_symbols[name] == vector_symbols["Default_Handler"]:
            raise SystemExit(f"Missing handler for {name} in {label}")
    print(f"Verified all 79 STM32WB55 vector slots in {label}")

verify_vectors(payload, symbols, base, "stage 01 main firmware")
if b"apps_data/busy_ir/management.key" not in payload:
    raise SystemExit("Missing BUSY Bar management service")
if (payload[316:332] != b"BUSY-BAR-IR-AP01"
        or int.from_bytes(payload[332:336], "little") != base + length):
    raise SystemExit("Incorrect stage 01 marker or application end address")

stage = (main / "updater.bin").read_bytes()
if (
    len(stage) > 128 * 1024
    or stage != (radio_dir / "updater.bin").read_bytes()
    or stage != Path(updater).with_suffix(".bin").read_bytes()
):
    raise SystemExit("Mismatched or oversized RAM updater")
verify_vectors(stage, symbols_for(updater), 0x20000000, "shared RAM updater")

firmware_end = symbols["__free_flash_start__"]
space = address - firmware_end
if firmware_end != base + length or space < 0:
    raise SystemExit("Main firmware extent disagrees with ELF layout or overlaps the radio")
sram2a_used = symbols["__sram2a_free__"] - symbols["__sram2a_start__"]
if sram2a_used > image.sram2a_1ks * 1024:
    raise SystemExit("The CPU1 mailbox overlaps BLE stack SRAM2A")

ob_fields = ("OB reference", "OB mask", "OB write mask")

def manifest_for(root, expected_firmware, expected_radio, step):
    manifest = dict(
        line.split(": ", 1)
        for line in (root / "update.fuf").read_text().splitlines()
        if ": " in line and not line.startswith("#")
    )
    if (
        manifest["Filetype"] != "Flipper firmware upgrade configuration"
        or manifest["Version"] != "2"
        or manifest["Target"] != "7"
        or not manifest["Info"].startswith(f"{step} ")
        or manifest["Loader"] != "updater.bin"
        or manifest["Firmware"] != expected_firmware
        or manifest["Radio"] != expected_radio
        or manifest["Resources"]
        or manifest["Splashscreen"]
    ):
        raise SystemExit(f"Unexpected update payload in stage {step}")
    for item, crc in (("Loader", "Loader CRC"), ("Radio", "Radio CRC")):
        binary = (root / manifest[item]).read_bytes() if manifest[item] else b""
        if zlib.crc32(binary) != int.from_bytes(bytes.fromhex(manifest[crc]), "little"):
            raise SystemExit(f"Update manifest has an incorrect CRC for {item}")
    return manifest

first = manifest_for(main, "firmware.dfu", "", "01")
# The updater selects the radio and option-byte groups from the nonempty radio
# and OB reference fields. Keep both groups absent for the main-only stage.
if (
    bytes.fromhex(first["Radio address"]) != bytes(4)
    or bytes.fromhex(first["Radio version"]) != bytes(6)
    or any(first[field] for field in ob_fields)
):
    raise SystemExit("Stage 01 must omit radio and option-byte changes")

second = manifest_for(radio_dir, "", "radio.bin", "02")
encoded_version = bytes.fromhex(second["Radio version"])
if (
    int.from_bytes(bytes.fromhex(second["Radio address"]), "little") != address
    or encoded_version[:3] != bytes(actual_version)
    or encoded_version[-1] != 1
):
    raise SystemExit("Stage 02 does not describe the pinned Full BLE stack")
if (radio_dir / "radio.bin").read_bytes() != Path(radio).read_bytes():
    raise SystemExit("Stage 02 contains the wrong radio binary")
ob = OptionBytesData("scripts/ob_custradio.data").gen_values().export()
for field, data in zip(ob_fields, (ob.reference, ob.compare_mask, ob.write_mask)):
    if bytes.fromhex(second[field]) != bytes(data):
        raise SystemExit("Stage 02 option bytes differ from upstream's custom-radio profile")

def verify_archive(root, archive, payload_file):
    files = ("update.fuf", "updater.bin", payload_file)
    with tarfile.open(archive, "r:gz") as package:
        members = {member.name: member for member in package.getmembers()}
        if set(members) != {root.name, *(f"{root.name}/{file}" for file in files)}:
            raise SystemExit(f"Unexpected files in {archive}")
        if not members[root.name].isdir():
            raise SystemExit(f"Unexpected package root in {archive}")
        for file in files:
            member = members[f"{root.name}/{file}"]
            if not member.isfile() or package.extractfile(member).read() != (root / file).read_bytes():
                raise SystemExit(f"Incorrect {file} in {archive}")

verify_archive(main, main_archive, "firmware.dfu")
verify_archive(radio_dir, radio_archive, "radio.bin")

print(f"Verified stage 01 main only and stage 02 ST Full BLE {version} at 0x{address:08X}")
print(f"Main firmware leaves {space} bytes before the radio. CPU1 mailbox uses {sram2a_used} SRAM2A bytes.")
PY

(
    cd -- "$lock_dir"
    for artifact in "$main_artifact" "$radio_artifact"; do
        if command -v sha256sum >/dev/null; then
            sha256sum "$artifact"
        else
            shasum -a 256 "$artifact"
        fi > "$artifact.sha256"
    done
)
mkdir -p dist/f7-C
for package in "$main_package" "$radio_package"; do
    rm -rf -- "dist/f7-C/$package"
    mv -- "$lock_dir/$package" "dist/f7-C/$package"
done
for artifact in "$main_artifact" "$radio_artifact"; do
    mv -- "$lock_dir/$artifact" "$lock_dir/$artifact.sha256" "$output_dir/"
done

printf '\nInstall stage 01 first and verify that the Flipper boots before installing stage 02.\n\n'
printf '%s\n' "$output_dir/$main_artifact" "$output_dir/$main_artifact.sha256" \
    "$output_dir/$radio_artifact" "$output_dir/$radio_artifact.sha256"
