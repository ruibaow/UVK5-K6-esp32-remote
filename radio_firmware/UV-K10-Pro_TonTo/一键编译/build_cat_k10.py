#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""
UV-K10 Pro (TonTo / F4HWN Fusion v7.0.0, PY32F071) CAT 注入固件 —— 一键编译并校验。

流程：定位源码 -> 幂等打补丁(0x0801/0x0803) -> 探测工具链 -> CMake K10-ZH preset
      -> 静态校验(命令常量/混淆表/键值) -> 复制成品到发布目录 + 算 SHA256。

与 K1/Dondji v5.3.1 注入的差异（v7 源码结构不同）：
  - UART_Send(const void*, uint32_t) 无 Port 参数（注入模块已适配）。
  - 顶层 CMake 用 option()/enable_feature 结构不同；构建预设 K10-ZH。
  - keyboard.c 原生已有 gKeyFromSerial 按键注入(屏蔽 PTT)，本补丁另起通道、
    不依赖它，避免 ENABLE_K5VIEWER 开关耦合。
  - 物理 UART 口 UART_PORT_UART == 0；K10_StockCommand 不拦截 0801/0803。

用法：
  python build_cat_k10.py                 # 自动查找源码/工具链
  python build_cat_k10.py --src D:\path   # 指定已有的 TonTo v1.0.2 源码目录
  python build_cat_k10.py --check         # 只校验现有成品，不编译
"""

import os, sys, re, shutil, subprocess, hashlib, argparse

ROOT   = os.path.dirname(os.path.abspath(__file__))          # .../一键编译
PKG    = os.path.dirname(ROOT)                               # .../UV-K10-Pro-独立项目（自包含，不依赖发布包）
PATCH  = os.path.join(ROOT, "补丁源")

REPO   = "https://github.com/iittu/TonTo-uvk10pro.git"
TAG    = "v1.0.2"
EXE    = "f4hwn.k10"

# 源码默认位置（本适配目录内）
DEFAULT_SRC = os.path.join(PKG, "_源码_TonTo_v1.0.2")
BUILD_SUB   = os.path.join("build", "K10-ZH")
PRESET      = "K10-ZH"

OUT_DIR = os.path.join(PKG, "固件输出")
OUT_BIN = os.path.join(OUT_DIR, "TonTo-v1.0.2-CAT注入.bin")
OUT_ELF = os.path.join(OUT_DIR, "TonTo-v1.0.2-CAT注入.elf")
OUT_HEX = os.path.join(OUT_DIR, "TonTo-v1.0.2-CAT注入.hex")

# ---------- 工具函数 ----------
def log(*a): print("[build]", *a, flush=True)
def die(msg):
    print("\n[错误] " + msg, file=sys.stderr, flush=True)
    sys.exit(1)

def run(cmd, cwd=None, env=None, check=True):
    log("$ " + (cmd if isinstance(cmd, str) else " ".join(cmd)))
    r = subprocess.run(cmd, cwd=cwd, env=env, shell=isinstance(cmd, str),
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    out = r.stdout.decode("utf-8", "replace")
    print(out[-6000:], flush=True)
    if check and r.returncode != 0:
        die("命令失败 (exit %d): %s" % (r.returncode, cmd if isinstance(cmd,str) else " ".join(cmd)))
    return r.returncode, out

def sha256(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()

def preflight(src=None):
    log("输入 / 输出路径（先核对，再动手）：")
    log("  补丁源 :", PATCH)
    log("  源码   :", src if src else "(按 --src -> 默认目录 -> 克隆 顺序查找)")
    log("  构建   :", os.path.join(src, BUILD_SUB) if src else "<确定源码后显示>")
    log("  输出   :", OUT_DIR)
    for p in (OUT_BIN, OUT_ELF, OUT_HEX):
        log("           ", p)
    log("  说明   : 本脚本只编译，不烧电台；刷机请按文档用 K10 DFU 工具自行完成。")

def check_only():
    log("=" * 56)
    log("校验模式：只检查现有成品，不编译、不烧录")
    log("=" * 56)
    preflight()
    if not os.path.isfile(OUT_BIN):
        die("找不到成品 bin: " + OUT_BIN)
    size = os.path.getsize(OUT_BIN)
    log("现有成品:", OUT_BIN)
    log("大小: %d B" % size)
    log("SHA256:", sha256(OUT_BIN))

# ---------- 1. 源码 ----------
def locate_src(args):
    if args.src:
        src = os.path.abspath(args.src)
        if not os.path.isfile(os.path.join(src, "App", "CMakeLists.txt")):
            die("--src 指向的目录不像 TonTo/Fusion 源码（缺 App/CMakeLists.txt）: " + src)
        return src
    if os.path.isfile(os.path.join(DEFAULT_SRC, "App", "CMakeLists.txt")):
        log("找到已有源码:", DEFAULT_SRC)
        return DEFAULT_SRC
    log("未找到源码，从 GitHub 克隆 %s 到 %s ..." % (TAG, DEFAULT_SRC))
    run(["git", "clone", "--depth", "1", "--branch", TAG, REPO, DEFAULT_SRC])
    return DEFAULT_SRC

# ---------- 2. 幂等打补丁 ----------
def patch_file(path, anchor, insert, marker):
    """若 marker 已在文件中则跳过；否则在 anchor 首次出现处插入 insert。"""
    with open(path, "r", encoding="utf-8", errors="surrogateescape") as f:
        s = f.read()
    if marker in s:
        log("  已打补丁，跳过:", os.path.basename(path))
        return False
    if anchor not in s:
        die("补丁锚点未找到，源码版本可能不匹配: %s\n  锚点=%r" % (path, anchor[:100]))
    s2 = s.replace(anchor, insert, 1)
    with open(path, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(s2)
    log("  已打补丁:", os.path.basename(path))
    return True

def apply_patches(src):
    log("检查/应用 CAT 补丁 ...")
    # 复制注入模块
    for name in ("uvk5_dock.c", "uvk5_dock.h"):
        dst = os.path.join(src, "App", "app", name)
        shutil.copyfile(os.path.join(PATCH, name), dst)
    log("  已就位: uvk5_dock.c / .h")

    p = lambda rel: os.path.join(src, rel)

    # [1] 顶层 CMakeLists: option（v7 只有 option(DEV ...)，锚点用它）
    patch_file(p("CMakeLists.txt"),
        'option(DEV "Prepare the rolling Fusion development firmware" OFF)',
        'option(DEV "Prepare the rolling Fusion development firmware" OFF)\n'
        '# UV-K10 / ESP32 remote controller CAT (DOCK) commands 0x0801/0x0803\n'
        'option(ENABLE_UVK5_DOCK "UV-K10 ESP32 remote CAT injection" ON)',
        'option(ENABLE_UVK5_DOCK')

    # [1b] 固定 BUILD_COMMIT（可复现）
    with open(p("CMakeLists.txt"), "r", encoding="utf-8", errors="surrogateescape") as f:
        s = f.read()
    if 'FIXED_BY_K10_CAT_BUILD' not in s:
        anchor = ('    if(NOT BUILD_COMMIT)\n'
                  '        set(BUILD_COMMIT "unknown")\n'
                  '    endif()\nendif()')
        fixed = anchor + '\n\n# FIXED_BY_K10_CAT_BUILD: reproducible build regardless of .git\nset(BUILD_COMMIT "v1.0.2-k10-dock")'
        s2 = s.replace(anchor, fixed, 1)
        if s2 == s:
            die("固定 BUILD_COMMIT 的锚点未找到，顶层 CMakeLists.txt 版本不匹配")
        with open(p("CMakeLists.txt"), "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
            f.write(s2)
        log("  已固定 BUILD_COMMIT=v1.0.2-k10-dock (可复现)")

    # [2] App/CMakeLists: enable_feature（v7 的 ENABLE_UART 块末尾是 )\n\nif(ENABLE_USB)）
    patch_file(p("App/CMakeLists.txt"),
        'enable_feature(ENABLE_UART\n    driver/uart.c\n    # driver/aes.c\n)\n\nif(ENABLE_USB)',
        'enable_feature(ENABLE_UART\n    driver/uart.c\n    # driver/aes.c\n)\n\n'
        '# UV-K10 / ESP32 remote CAT (DOCK) injection: 0x0801 key + 0x0803 screen dump\n'
        'enable_feature(ENABLE_UVK5_DOCK\n    app/uvk5_dock.c\n)\n\nif(ENABLE_USB)',
        'enable_feature(ENABLE_UVK5_DOCK')

    # [3] uart.c include
    patch_file(p("App/app/uart.c"),
        '#include "version.h"',
        '#include "version.h"\n#include "app/uvk5_dock.h"',
        '#include "app/uvk5_dock.h"')

    # [4] uart.c switch cases（插到 0x0602 RW_BK_REGS 块的 #endif 之后、switch 结束前；v7 有 K5VIEWER lock 尾）
    patch_file(p("App/app/uart.c"),
        '        case 0x0602:\n            CMD_0602_WriteBK4819Reg(pUART_Command->Buffer);\n'
        '            break;\n#endif\n    } // switch',
        '        case 0x0602:\n            CMD_0602_WriteBK4819Reg(pUART_Command->Buffer);\n'
        '            break;\n#endif\n\n'
        '#ifdef ENABLE_UVK5_DOCK\n'
        '        case 0x0801: // simulate key (incl. PTT hold/release)\n'
        '            UVK5_DOCK_CMD_0801(Port, pUART_Command->Buffer);\n'
        '            break;\n\n'
        '        case 0x0803: // screen dump (PvtTony incremental format)\n'
        '            UVK5_DOCK_CMD_0803(Port, pUART_Command->Buffer);\n'
        '            break;\n#endif\n    } // switch',
        'UVK5_DOCK_CMD_0803(Port')

    # [5] keyboard.c include（v7 已有 gKeyFromSerial 机制，本补丁独立通道）
    patch_file(p("App/driver/keyboard.c"),
        '#include "misc.h"',
        '#include "misc.h"\n#include "app/uvk5_dock.h"',
        '#include "app/uvk5_dock.h"')

    # [6] keyboard.c KEYBOARD_Poll 开头（v7 有两个同名定义：K5VIEWER 开/关，两处都插）
    src_kb = p("App/driver/keyboard.c")
    with open(src_kb, "r", encoding="utf-8", errors="surrogateescape") as f:
        s = f.read()
    inject_block = ('KEY_Code_t KEYBOARD_Poll(void)\n{\n'
        '#ifdef ENABLE_UVK5_DOCK\n'
        '    // PTT/key held from ESP32 CAT (0x0801): return it continuously so the\n'
        '    // debounce + PTT path in app.c sees a stable key-down. Released by\n'
        '    // CAT KEY_INVALID or the watchdog in UVK5_DOCK_Tick().\n'
        '    {\n'
        '        const uint8_t hold = UVK5_DOCK_GetHoldKey();\n'
        '        if (hold != KEY_INVALID)\n'
        '            return (KEY_Code_t)hold;\n'
        '    }\n'
        '#endif\n\n')
    marker = 'UVK5_DOCK_GetHoldKey()'
    if marker not in s:
        anchor = 'KEY_Code_t KEYBOARD_Poll(void)\n{\n'
        n = s.count(anchor)
        if n == 0:
            die("keyboard.c 未找到 KEYBOARD_Poll 定义")
        s = s.replace(anchor, inject_block)
        with open(src_kb, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
            f.write(s)
        log("  已打补丁: keyboard.c KEYBOARD_Poll x%d" % n)
    else:
        log("  已打补丁，跳过: keyboard.c KEYBOARD_Poll")

    # [7] app.c include
    patch_file(p("App/app/app.c"),
        '#if defined(ENABLE_UART) || defined(ENABLE_USB)\n'
        '    #include "app/uart.h"\n    #include "scheduler.h"\n#endif',
        '#if defined(ENABLE_UART) || defined(ENABLE_USB)\n'
        '    #include "app/uart.h"\n    #include "scheduler.h"\n#endif\n'
        '#ifdef ENABLE_UVK5_DOCK\n    #include "app/uvk5_dock.h"\n#endif',
        '#include "app/uvk5_dock.h"')

    # [8] app.c Tick（v7: void APP_TimeSlice10ms(void)\n{\n 后首行非 gNextTimeslice，用函数开头锚点）
    src_app = p("App/app/app.c")
    with open(src_app, "r", encoding="utf-8", errors="surrogateescape") as f:
        s = f.read()
    if 'UVK5_DOCK_Tick();' not in s:
        anchor = 'void APP_TimeSlice10ms(void)\n{\n'
        if anchor not in s:
            die("app.c 未找到 APP_TimeSlice10ms 定义")
        s = s.replace(anchor,
            'void APP_TimeSlice10ms(void)\n{\n\n'
            '#ifdef ENABLE_UVK5_DOCK\n'
            '    UVK5_DOCK_Tick(); // PTT watchdog: auto-release if ESP32 stops refreshing\n'
            '#endif\n', 1)
        with open(src_app, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
            f.write(s)
        log("  已打补丁: app.c APP_TimeSlice10ms")
    else:
        log("  已打补丁，跳过: app.c APP_TimeSlice10ms")

# ---------- 3. 工具链 ----------
def setup_toolchain():
    env = os.environ.copy()
    extra = []

    gcc = shutil.which("arm-none-eabi-gcc")
    if not gcc:
        candidates = [
            os.path.expanduser(r"~\.platformio\packages\toolchain-gccarmnoneeabi\bin"),
            r"C:\Users\%USERNAME%\.platformio\packages\toolchain-gccarmnoneeabi\bin",
        ]
        for d in candidates:
            d = os.path.expandvars(d)
            if os.path.isfile(os.path.join(d, "arm-none-eabi-gcc.exe")):
                extra.append(d)
                gcc = os.path.join(d, "arm-none-eabi-gcc.exe")
                break
    if not gcc:
        die("未找到 arm-none-eabi-gcc。请先安装 PlatformIO（会自动带 ARM 工具链）。")
    toolbin = os.path.dirname(gcc)
    extra.append(toolbin)
    env["PATH"] = os.pathsep.join(extra + [env.get("PATH", "")])
    log("ARM 工具链:", toolbin)

    cmake = shutil.which("cmake") or shutil.which("cmake", path=env["PATH"])
    ninja = shutil.which("ninja") or shutil.which("ninja", path=env["PATH"])
    if not cmake or not ninja:
        try:
            import cmake as _c, ninja as _n
            env["PATH"] = os.pathsep.join([_c.CMAKE_BIN_DIR, _n.BIN_DIR, env["PATH"]])
            cmake = shutil.which("cmake", path=env["PATH"])
            ninja = shutil.which("ninja", path=env["PATH"])
        except Exception as e:
            die("cmake/ninja 未找到: %s" % e)
    log("cmake:", cmake, "| ninja:", ninja)
    return env, cmake, toolbin

# ---------- 4. 编译 ----------
def build(src, env, cmake):
    bdir = os.path.join(src, "build", PRESET)
    run([cmake, "--preset", PRESET], cwd=src, env=env)
    run([cmake, "--build", bdir], cwd=src, env=env)
    # 找产物
    cands = [os.path.join(bdir, EXE + ".bin"),
             os.path.join(bdir, EXE, EXE + ".bin")]
    for c in cands:
        if os.path.isfile(c):
            return bdir, c
    # 兜底：递归找 .bin
    hits = []
    for root, _, files in os.walk(bdir):
        for f in files:
            if f.endswith(".bin"):
                hits.append(os.path.join(root, f))
    if hits:
        log("候选 bin:", hits)
        return bdir, hits[0]
    die("编译未产出 bin（查找 %s 及子目录）" % cands)

# ---------- 5. 校验 ----------
def verify(src, bdir, binp, toolbin):
    log("产物 bin:", binp)
    elf = binp[:-4] + ".elf"
    objdump = os.path.join(toolbin, "arm-none-eabi-objdump.exe")
    if not os.path.isfile(objdump):
        objdump = shutil.which("arm-none-eabi-objdump") or ""
    if objdump and os.path.isfile(elf):
        rc, out = run([objdump, "-d", elf], check=False)
        ok0801 = "00000801" in out or "#0x801" in out
        ok0803 = "00000803" in out or "#0x803" in out
        log("校验 0x0801 case:", "OK" if ok0801 else "未见")
        log("校验 0x0803 case:", "OK" if ok0803 else "未见")
        if not (ok0801 and ok0803):
            die("反汇编未同时发现 0x0801/0x0803，请检查补丁是否生效")
    else:
        log("跳过反汇编校验（未找到 objdump 或 elf）")
    # 混淆表三方一致
    dock = open(os.path.join(src, "App", "app", "uvk5_dock.c"), encoding="utf-8").read()
    m = re.search(r"UVK5_OBF\[16\]\s*=\s*\{(.*?)\}", dock, re.S)
    if not m:
        die("注入模块未找到 UVK5_OBF 表")
    tbl = re.findall(r"0x([0-9A-Fa-f]{2})", m.group(1))
    mine = "".join(x.upper() for x in tbl)
    ref  = "166C14E62E910D402135D5401303E980"
    log("校验混淆表:", "OK(与ESP32一致)" if mine == ref else "不一致! %s" % mine)
    if mine != ref:
        die("混淆表与 ESP32 侧不一致")
    # 键值 PTT=16 / INVALID=19（按源码顺序数逗号，忽略注释与 #ifdef 块）
    kb = open(os.path.join(src, "App", "driver", "keyboard.h"), encoding="utf-8").read()
    enum = re.search(r"enum KEY_Code_e\s*\{(.*?)\};", kb, re.S).group(1)
    # 去掉 // 注释 和 #ifdef...#endif，再提取形如 KEY_xxx 的记号（含 KEY_0 = 0）
    enum = re.sub(r"//[^\n]*", "", enum)
    enum = re.sub(r"#ifdef[^\n]*\n.*?#endif", "", enum, flags=re.S)
    names = re.findall(r"\b(KEY_[A-Za-z0-9_]+)", enum)
    ptt = names.index("KEY_PTT"); inv = names.index("KEY_INVALID")
    log("校验键值: KEY_PTT=%d KEY_INVALID=%d (共%d键)" % (ptt, inv, len(names)))
    if ptt != 16 or inv != 19:
        die("键值与 ESP32 侧不一致（期望 PTT=16 INVALID=19）")

# ---------- 6. 归档 ----------
def archive(bdir, binp):
    os.makedirs(OUT_DIR, exist_ok=True)
    elf = binp[:-4] + ".elf"
    # hex 由 objcopy 生成
    hexp = binp[:-4] + ".hex"
    pairs = [(binp, OUT_BIN)]
    if os.path.isfile(elf):
        pairs.append((elf, OUT_ELF))
    if os.path.isfile(hexp):
        pairs.append((hexp, OUT_HEX))
    for s, t in pairs:
        shutil.copyfile(s, t)
        log("归档:", t, os.path.getsize(t), "bytes")
    log("成品 SHA256:", sha256(OUT_BIN))

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", help="已有的 TonTo v1.0.2 源码目录")
    ap.add_argument("--check", action="store_true", help="只校验现有 bin，不编译、不烧录")
    args = ap.parse_args()
    log("=" * 56)
    log("UV-K10 Pro (TonTo v1.0.2) CAT 注入固件 一键编译")
    log("=" * 56)

    if args.check:
        check_only()
        return

    src = locate_src(args)
    log("源码目录:", src)
    preflight(src)
    apply_patches(src)
    env, cmake, toolbin = setup_toolchain()
    bdir, binp = build(src, env, cmake)
    verify(src, bdir, binp, toolbin)
    archive(bdir, binp)
    log("=" * 56)
    log("完成！成品已更新到:")
    log("  " + OUT_BIN)
    log("注意：本脚本未做任何烧录操作，仅编译产出固件。")
    log("=" * 56)

if __name__ == "__main__":
    main()
