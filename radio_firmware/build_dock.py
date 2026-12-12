# -*- coding: utf-8 -*-
"""Replicates: make build ENABLE_CHINESE_FULL=4 ENABLE_PINYIN=1 ENABLE_SPECTRUM=1
              ENABLE_FMRADIO=1 ENABLE_DOCK=1 ENABLE_UART_RW_BK_REGS=1
on Windows, without GNU make. Produces LOSEHU132H.bin (packed)."""
import os, subprocess, sys, shutil
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.abspath(__file__))
os.chdir(ROOT)

# ---- toolchain ----
# 自动探测 arm-none-eabi 工具链目录：
#   1) 环境变量 ARM_TOOLCHAIN_BIN
#   2) PlatformIO 默认包目录 (~/.platformio/packages/toolchain-gccarmnoneeabi/bin)
#   3) 系统 PATH
def _find_toolchain_bin():
    env = os.environ.get("ARM_TOOLCHAIN_BIN")
    candidates = []
    if env:
        candidates.append(env)
    home = os.path.expanduser("~")
    candidates.append(os.path.join(home, ".platformio", "packages", "toolchain-gccarmnoneeabi", "bin"))
    for c in candidates:
        if os.path.exists(os.path.join(c, "arm-none-eabi-gcc.exe") if os.name == "nt"
                          else os.path.join(c, "arm-none-eabi-gcc")):
            return c
    return ""  # 回退到 PATH

PIO_PKG = _find_toolchain_bin()
_exe = ".exe" if os.name == "nt" else ""
CC = os.path.join(PIO_PKG, "arm-none-eabi-gcc" + _exe) if PIO_PKG else "arm-none-eabi-gcc"
OBJCOPY = os.path.join(PIO_PKG, "arm-none-eabi-objcopy" + _exe) if PIO_PKG else "arm-none-eabi-objcopy"
SIZE = os.path.join(PIO_PKG, "arm-none-eabi-size" + _exe) if PIO_PKG else "arm-none-eabi-size"

TARGET = "firmware"
AUTHOR_STRING = "LOSEHU"
VERSION_STRING = "NOGIT"
PACKED_FILE_SUFFIX = "LOSEHU132H"   # CHINESE_FULL=4 + PINYIN=1

# mode: ref  = official H flags exactly (no DOCK, no BKREGS, -Os)
#       dock = official H + ENABLE_DOCK (-Os)
#       dockbk = official H + ENABLE_DOCK + ENABLE_UART_RW_BK_REGS (-Os)
#       (default) = ship build: + DOCK + BKREGS with -Oz
MODE = sys.argv[1] if len(sys.argv) > 1 else "ship"

# ---- OBJS (mirrors Makefile conditionals for this flag set) ----
OBJS = ["start.o", "init.o", "app/messenger.o",
        "external/printf/printf.o",
        "driver/adc.o", "driver/aes.o", "driver/backlight.o", "driver/bk1080.o",
        "driver/bk4819.o", "driver/crc.o", "driver/eeprom.o", "driver/rtc.o",
        "driver/gpio.o", "driver/i2c.o", "driver/keyboard.o", "driver/spi.o",
        "driver/st7565.o", "driver/system.o", "driver/systick.o", "driver/uart.o",
        "app/action.o", "app/app.o", "app/chFrScanner.o", "app/common.o",
        "app/doppler.o", "app/dtmf.o", "app/flashlight.o", "app/fm.o", "app/generic.o",
        "app/main.o", "app/menu.o", "app/spectrum.o", "app/scanner.o",
        "app/uart.o", "am_fix.o",
        "audio.o", "bitmaps.o", "board.o", "dcs.o", "font.o", "frequencies.o",
        "functions.o", "helper/battery.o", "helper/boot.o", "misc.o", "radio.o",
        "scheduler.o", "settings.o",
        "ui/battery.o", "ui/fmradio.o", "ui/helper.o", "ui/inputbox.o",
        "ui/main.o", "ui/menu.o", "ui/scanner.o", "ui/status.o", "ui/ui.o",
        "ui/welcome.o", "version.o", "main.o"]

# ---- CFLAGS ----
OPT = "-Oz" if MODE == "ship" else "-Os"
CFLAGS = [OPT, "-Wall", "-Wno-error", "-mcpu=cortex-m0", "-fno-builtin",
          "-fshort-enums", "-fno-delete-null-pointer-checks", "-std=c2x",
          "-MMD", "-w", "-flto=auto", "-Wextra"]
DEFINES_ON = ["ENABLE_SPECTRUM", "ENABLE_DOPPLER", "ENABLE_WARNING", "ENABLE_PINYIN",
              "ENABLE_TURN", "ENABLE_SWD", "ENABLE_FMRADIO", "ENABLE_UART",
              "ENABLE_BIG_FREQ", "ENABLE_VOX",
              "ENABLE_KEEP_MEM_NAME", "ENABLE_WIDE_RX", "ENABLE_NO_CODE_SCAN_TIMEOUT",
              "ENABLE_AM_FIX", "ENABLE_SQUELCH_MORE_SENSITIVE",
              "ENABLE_FASTER_CHANNEL_SCAN", "ENABLE_RSSI_BAR",
              "ENABLE_COPY_CHAN_TO_VFO", "ENABLE_SCAN_RANGES",
              "ENABLE_DTMF_CALLING", "ENABLE_FLASHLIGHT",
              "ENABLE_CUSTOM_SIDEFUNCTIONS", "ENABLE_SIDEFUNCTIONS_SEND"]
if MODE in ("dock", "dockbk", "ship"):
    DEFINES_ON.append("ENABLE_DOCK")
if MODE in ("dockbk", "ship"):
    DEFINES_ON.append("ENABLE_UART_RW_BK_REGS")
CFLAGS += ["-D" + d for d in DEFINES_ON]
CFLAGS += ["-DENABLE_EEPROM_TYPE=0", "-DENABLE_CHINESE_FULL=4",
           '-DPACKED_FILE_SUFFIX="%s"' % PACKED_FILE_SUFFIX,
           "-DPRINTF_INCLUDE_CONFIG_H",
           '-DAUTHOR_STRING="%s"' % AUTHOR_STRING,
           '-DVERSION_STRING="%s"' % VERSION_STRING]

ASFLAGS = ["-c", "-mcpu=cortex-m0"]
LDFLAGS = [OPT, "-z", "noexecstack", "-mcpu=cortex-m0", "-nostartfiles",
           "-Wl,-T,firmware.ld", "-Wl,--gc-sections", "--specs=nano.specs"]
INC = ["-I", ROOT,
       "-I", os.path.join(ROOT, "external", "CMSIS_5", "CMSIS", "Core", "Include"),
       "-I", os.path.join(ROOT, "external", "CMSIS_5", "Device", "ARM", "ARMCM0", "Include")]

def compile_obj(obj):
    src_c = obj[:-2] + ".c"
    if obj == "start.o":
        cmd = [CC] + ASFLAGS + ["start.S", "-o", obj]
    else:
        if not os.path.exists(src_c):
            return (obj, "MISSING SOURCE " + src_c)
        cmd = [CC] + CFLAGS + INC + ["-c", src_c, "-o", obj]
    r = subprocess.run(cmd, capture_output=True, text=True)
    return (obj, (r.stderr or "") if r.returncode else "")

def main():
    if os.path.exists(TARGET):
        os.remove(TARGET)
    errs = []
    with ThreadPoolExecutor(max_workers=8) as ex:
        for obj, err in ex.map(compile_obj, OBJS):
            if err:
                errs.append((obj, err))
    if errs:
        for obj, err in errs[:10]:
            print("=== FAIL", obj)
            print(err[:2000])
        sys.exit("compile errors: %d" % len(errs))
    r = subprocess.run([CC] + LDFLAGS + OBJS + ["-o", TARGET], capture_output=True, text=True)
    if r.returncode:
        sys.exit("LINK FAILED\n" + r.stdout + r.stderr)
    subprocess.run([OBJCOPY, "-O", "binary", TARGET, TARGET + ".bin"], check=True)
    subprocess.run([SIZE, TARGET], check=True)
    print("MODE=%s firmware.bin = %d bytes (limit 61440)" % (MODE, os.path.getsize(TARGET + ".bin")))
    if MODE != "ship":
        return
    # pack
    out = PACKED_FILE_SUFFIX + ".bin"
    r = subprocess.run([sys.executable, "fw-pack.py", TARGET + ".bin", AUTHOR_STRING, out],
                       capture_output=True, text=True)
    print(r.stdout)
    if r.returncode or not os.path.exists(out):
        sys.exit("fw-pack FAILED\n" + r.stdout + r.stderr)
    print("OK ->", os.path.abspath(out), os.path.getsize(out), "bytes")

if __name__ == "__main__":
    main()
