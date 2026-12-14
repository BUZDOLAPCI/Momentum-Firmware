from pathlib import Path

with Path("fbt_options.py").open("rb") as options:
    exec(compile(options.read(), options.name, "exec"))

FIRMWARE_APPS["default"].append("ir_bridge")
COPRO_STACK_TYPE = "ble_full"
COPRO_STACK_BIN = "stm32wb5x_BLE_Stack_full_fw.bin"
COPRO_STACK_ADDR = "0x080CE000"
