# CAT 代码逐行解析（ESP32 侧 ↔ 固件侧实证）

> 本文把所有"涉及 CAT 的代码"明确列出，并与真实固件源码逐字节对照。
> 所有结论基于实际源码，非推测。源码链接与行号见文末。
>
> **术语先厘清**：本项目里 "CAT" = 串口远控，在 UV-K5 开源生态里叫 **DOCK**（源自 nicsure/QuanshengDock）。两者是同一个东西。

---

## 0. 一张图看懂 CAT 代码分布

```
┌───────────────────── ESP32 侧（本项目，发送方）─────────────────────┐
│  uvk5_proto.h/.cpp   协议栈：帧格式 / 混淆表 / CRC / 命令码 / 载荷构建 │
│  radio_driver.cpp    驱动层：send/transact/探测固件/按键/抓屏/设频     │
│  app_core.cpp        应用层：周期轮询、PTT、事件广播                  │
└──────────────────────────────┬──────────────────────────────────────┘
                               │ UART (K 头 TX/RX, 38400/8N1)
┌──────────────────────────────▼──────────────────────────────────────┐
│  电台固件（接收方）                                                   │
│  经典 DOCK : app/uart.c  CMD_0514/0801/0803/0850/0870 ... ← ENABLE_DOCK│
│  V3 F4HWN  : App/app/uart.c 只有 0514/051B/051D/0527/0601...（无 DOCK）│
│              + App/k5viewer.c 私有屏幕镜像协议（K5Viewer）            │
└─────────────────────────────────────────────────────────────────────┘
```

**关键结论先行**：ESP32 侧的协议栈是**逐字节对标经典 DOCK 固件**写的，所以只要电台固件里有 `ENABLE_DOCK` 那一组命令处理，CAT 就通。

---

## 1. ESP32 侧 CAT 代码清单

### 1.1 `src/uvk5_proto.h` — 协议定义（CAT 的数据格式）

**① 线格式（第 6-20 行注释）**——这是整个 CAT 的基石：

```
AB CD | Size:u16 LE | obf(payload[Size] + CRC:u16 LE) | DC BA
payload = opcode:u16 LE + param_len:u16 LE + params
Size    = 4 + param_len
整帧长度 = Size + 8
```

- **帧头** `0xABCD`、帧尾 `0xDCBA`（小端写线上就是 `AB CD` / `DC BA`）
- **混淆**：16 字节循环 XOR，对 payload 和 CRC **一起**做，索引从 payload 首字节起 0
- **CRC**：CRC-16/XMODEM（poly 0x1021，init 0，无反射无末异或），**只对明文 payload**算
- 主机发的命令必须带真 CRC（固件校验，错则静默丢弃）；电台回复的 CRC 槽是假的（填 `obf(0xFFFF)`），**解析时不校验**

**② 混淆表（对应 `uvk5_proto.cpp:5-8`）**：

```c
const uint8_t uvk5_obf[16] = {
    0x16, 0x6C, 0x14, 0xE6, 0x2E, 0x91, 0x0D, 0x40,
    0x21, 0x35, 0xD5, 0x40, 0x13, 0x03, 0xE9, 0x80
};
```

**③ 命令码（第 69-115 行）—— CAT 所有功能都在这张表里**：

| 命令 | 码 | 方向 | 作用 | 经典 | V3 |
|---|---|---|---|---|---|
| `UVK5_CMD_HELLO` | 0x0514 | →回 0x0515 | 会话初始化/固件探测 | ✓ | ✓ |
| `UVK5_CMD_EEPROM_READ` | 0x051B | →回 0x051C | 读 EEPROM | ✓ | ✓ |
| `UVK5_CMD_EEPROM_WRITE` | 0x051D | →回 0x051E | 写 EEPROM | ✓ | ✓ |
| `UVK5_CMD_RSSI` | 0x0527 | →回 0x0528 | 读信号强度 | ✓ | 部分 |
| `UVK5_CMD_ADC` | 0x0529 | →回 0x052A | 读电量 | ✓ | 部分 |
| `UVK5_CMD_KEY` | **0x0801** | 无回复 | **模拟按键（PTT 就靠它）** | ✓ | ✗ |
| `UVK5_CMD_SCREEN` | **0x0803** | →屏幕帧 | **屏幕转储（WebUI 镜像就靠它）** | ✓ | ✗ |
| `UVK5_CMD_REG_WRITE` | 0x0850 | 无回复 | 写 BK4819 寄存器 | ✓ | ✗ |
| `UVK5_CMD_REG_READ` | 0x0851 | →回 0x0951 | 读 BK4819 寄存器 | ✓ | ✗ |
| `UVK5_CMD_HW_ENTER/EXIT` | 0x0870/71 | — | 进入/退出全控 | ✓ | ✗ |
| `UVK5_CMD_SET_VFO` | **0x0873** | →回 0x0874 | **V3 设频** | ✗ | ✓ |
| `UVK5_CMD_SET_MOD_V3` | 0x0877 | →回 0x0878 | V3 设调制 | ✗ | ✓ |

> 注意 0x0873 在经典固件里是"背光开"，在 V3 里是"设 VFO"——同一码不同含义，这是探测固件类型的依据之一。

**④ 按键码（第 117-124 行）**：`UVK5_KEY_PTT = 16`（PTT 就是这个值），`UVK5_KEY_0..9/MENU/UP/DOWN/...`。

### 1.2 `src/uvk5_proto.cpp` — 协议实现（CAT 的编码/解码）

| 函数 | 行号 | 作用 |
|---|---|---|
| `uvk5_build_frame()` | 39-78 | **组帧**：明文 payload → CRC → XOR 混淆 → 加 `ABCD`/`DCBA` 头尾 |
| `uvk5_parser_feed()` | 86-165 | **流式解析**：逐字节喂入，收齐一帧后反混淆、拆 opcode/参数；0x0803 单独走 ext 大缓冲 |
| `uvk5_params_key()` | 198-204 | 组 0x0801 参数：`[key][pad][timestamp:u32]` |
| `uvk5_params_set_vfo()` | 169-181 | 组 0x0873 参数：13 字节（rx/offset/ctcss/dir/narrow/power） |
| `uvk5_params_read_reg/write_reg()` | 183-196 | 组 0x0851/0x0850 参数 |
| `uvk5_params_hello/eeprom_read/eeprom_write()` | 206-233 | 组会话/EEPROM 参数 |

**组帧核心（第 48-77 行）**：

```c
// 1) 明文 payload = opcode + param_len + params
wr_u16(payload + 0, opcode);
wr_u16(payload + 2, (uint16_t)param_len);
memcpy(payload + 4, params, param_len);
// 2) CRC 只对明文 payload
uint16_t crc = uvk5_crc16_xmodem(payload, size);
// 3) obf(payload + CRC)，索引从 payload 首字节起 0
memcpy(body, payload, size);
body[size] = crc & 0xFF;  body[size+1] = crc >> 8;
for (size_t i = 0; i < size + 2; i++) body[i] ^= uvk5_obf[i % 16];
// 4) 组帧: AB CD | Size | body | DC BA
out[0]=0xAB; out[1]=0xCD; out[2]=size&0xFF; out[3]=size>>8;
memcpy(out+4, body, size+2);
out[4+size+2]=0xDC; out[5+size+2]=0xBA;
```

### 1.3 `src/radio_driver.cpp` — 驱动层（CAT 的收发调度）

| 函数 | 行号 | 作用 |
|---|---|---|
| `rx_task()` | 117-138 | 串口接收任务；0x0803 屏幕帧即时解码（ext 指针只在下次 feed 前有效），其余入队 |
| `send()` | 162-178 | 发命令（组帧 + 写串口，持写锁 `_wlock`） |
| `transact()` | 196-238 | 发命令 + 等指定回复（持事务锁 `_tlock`，带重试）——RSSI/电量/探测都走它 |
| `hello()` | 242-247 | 发 0x0514 等 0x0515（会话初始化） |
| `detect_firmware()` | 265-298 | **三步探测固件类型**（见下） |
| `send_key()` / `ptt_task()` | 368 / 144-154 | 按键；PTT 期间每 50ms 重发 `KEY_PTT`(=16)，防丢帧（与 nicsure 一致） |
| `handle_screen_frame()` | 448-462 | **解屏幕增量帧**：`[Diff]` + N 组 `[byte][col][line]` → 合并进 `_lcd[1024]` |
| `grab_screen()` | 464-487 | **发 0x0803 抓屏**，仅 `UVK5_FW_CLASSIC` 允许，等 2s 信号量 |
| `set_vfo()` | 501-518 | 发 0x0873 设频，仅 `UVK5_FW_V3` 允许 |

**固件探测三步法（`detect_firmware()` 第 269-292 行）**——这段直接决定 CAT 能力判定：

```c
// 1) 经典 DOCK: 0x0514 -> 0x0515 会话初始化（nicsure/losehu/egzumer 都支持）
for (int i = 0; i < 3; i++) {
    if (hello()) { _fw = UVK5_FW_CLASSIC; return _fw; }   // ← 识别为经典
    vTaskDelay(pdMS_TO_TICKS(150));
}
// 2) 读寄存器活性探测（nicsure 经典支持 0x0851）
if (probe(0x30)) { _fw = UVK5_FW_CLASSIC; return _fw; }
// 3) V3 移植: 空参数 0x0873 会回 0x0874 status
if (transact(UVK5_CMD_SET_VFO, nullptr, 0, UVK5_REP_SET_VFO, &rep, 500)) {
    _fw = UVK5_FW_V3; return _fw;                          // ← 识别为 V3
}
// 都不应答 → UVK5_FW_NONE（"检查 K 头 TX/RX 与固件 DOCK"）
```

**抓屏门控（`grab_screen()` 第 465 行）**——这是 V3 拿不到屏幕镜像的直接原因：

```c
if (_fw != UVK5_FW_CLASSIC || !_ready || !_serial) {
    snprintf(_err, sizeof(_err), "屏幕转储仅支持经典 DOCK 固件");
    return false;
}
```

### 1.4 `src/app_core.cpp` — 应用层（CAT 的调用时机）

| 行号 | 作用 |
|---|---|
| 227, 278 | 设计说明：周期用 0x0803 抓屏（+0x0527/0x0529）；0x0803 只读显存不碰 EEPROM，不触发 6 秒 PTT 屏蔽 |
| 289 | `screen_task` 门控：`!radio_state.trx_tx` 才抓屏（发射时让出串口保护 PTT） |
| 336-371 | 抓屏帧处理、频率设置委托、诊断寄存器读 |
| 565, 763 | WS 命令委托（0x0873 设频交低优先级任务，不卡 async_tcp） |
| 768 | 请求全量屏幕抓取（0x0803），结果以 `lcd` 消息广播 |

---

## 2. 固件侧对标代码（"对标 QuanshengDock"到底对标了什么）

### 2.1 经典 DOCK 固件：`nicsure/quansheng-dock-fw/app/uart.c`（1140 行）

这是本项目协议对标的**权威源码**。把关键代码逐段列出：

**① 编译开关（`Makefile` 第 43 行）**：

```makefile
ENABLE_DOCK ?= 1        # 默认开启 DOCK（=CAT）
# 第 255-256 行：
ifeq ($(ENABLE_DOCK),1)
    CFLAGS += -DENABLE_DOCK
endif
```

**② 混淆表（第 232-235 行）——与 ESP32 侧逐字节相同**：

```c
static const uint8_t Obfuscation[16] =
{ 0x16, 0x6C, 0x14, 0xE6, 0x2E, 0x91, 0x0D, 0x40,
  0x21, 0x35, 0xD5, 0x40, 0x13, 0x03, 0xE9, 0x80 };
```

**③ 命令结构（第 148-220 行，都在 `#ifdef ENABLE_DOCK` 内）**：

```c
typedef struct { Header_t Header; uint8_t Key; uint8_t Padding; uint32_t Timestamp; } CMD_0801_t; // simulate key press
typedef struct { Header_t Header; uint32_t Timestamp; } CMD_0803_t; // request screen memory
typedef struct { Header_t Header; uint16_t Length; uint16_t RegData[50]; } CMD_085X_t;
typedef struct { Header_t Header; ... } CMD_0872_t; // Set modulation
```

**④ 命令分发（第 1044-1135 行 `UART_HandleCommand()`）**：

```c
switch (UART_Command.Header.ID) {
    case 0x0514: CMD_0514(UART_Command.Buffer); break;   // 会话
    case 0x051B: CMD_051B(UART_Command.Buffer); break;   // 读 EEPROM
    case 0x051D: CMD_051D(UART_Command.Buffer); break;   // 写 EEPROM
    case 0x0527: CMD_0527(); break;                       // RSSI
    case 0x0529: CMD_0529(); break;                       // ADC/电量
    case 0x0601: CMD_0601_ReadBK4819Reg(...); break;      // 读寄存器（losehu 加的）
    case 0x0801: CMD_0801(UART_Command.Buffer); break;   // ★模拟按键
    case 0x0803: CMD_0803(); break;                       // ★屏幕转储
    case 0x0808: CMD_0808(...); break;                    // 扫描
    case 0x0850: CMD_0850(...); break;                    // 写寄存器
    case 0x0851: CMD_0851(...); break;                    // 读寄存器
    case 0x0860: case 0x0861: ...                         // GPIO
    case 0x0870: CMD_0870(); break;                       // 全控模式
    case 0x0888: CMD_0888(...); break;                    // 喷射扫描
}
```

**⑤ 模拟按键（第 741-754 行）——PTT 的固件侧实现**：

```c
static void CMD_0801(const uint8_t *pBuffer) {
    const CMD_0801_t *pCmd = (const CMD_0801_t *)pBuffer;
    const uint8_t key = pCmd->Key & 0x1f;
    const bool click = pCmd->Key & 32;
    if (key != KEY_INVALID) {
        gSimulateKey = key;        // ← 注入按键到固件按键系统
        gDebounceDefeat = 0;
    }
    gSimulateHold = click ? KEY_INVALID : key;   // ← 长按保持（PTT 关键）
}
```

**⑥ 屏幕转储——必须分清两个版本！**

- **nicsure 原版（第 756-760 行）**：发 `0xEF` + 1024 字节裸显存 `gStatusLine`

  ```c
  static void CMD_0803() {
      const uint8_t screenDumpIdByte = 0xEF;
      UART_Send(&screenDumpIdByte, 1);
      UART_Send(gStatusLine, 1024);
  }
  ```

- **本项目用的增量版（PvtTony 改制 losehu）**：发 `[Diff]` + N 组 `[byte][col][line]`，正好对应 ESP32 侧 `handle_screen_frame()` 的解析。

  > ⚠️ **这是发布时最容易踩的坑**：普通 DOCK 固件（nicsure/losehu 官方）的 0x0803 是裸显存，**和本项目的增量解析不兼容**，会导致屏幕镜像乱码/空白。必须用 **PvtTony 改制固件**，或者用本项目配套的定制固件。

**⑦ CRC 校验（第 1034-1039 行）——固件怎么验主机命令**：

```c
if (bIsEncrypted)
    for (i = 0; i < (Size + 2u); i++)
        UART_Command.Buffer[i] ^= Obfuscation[i % 16];   // 反混淆
CRC = UART_Command.Buffer[Size] | (UART_Command.Buffer[Size+1] << 8);
return (CRC_Calculate(UART_Command.Buffer, Size) != CRC) ? false : true;
```

**⑧ 回复加密切换（第 1029-1032 行）**：

```c
if (UART_Command.Header.ID == 0x0514) bIsEncrypted = false;  // 握手后明文
if (UART_Command.Header.ID == 0x6902) bIsEncrypted = true;   // 恢复加密
```

这解释了为什么 `uvk5_proto.h` 注释说"电台回复 CRC 槽是假的"——`SendReply()`（第 248-278 行）里 footer 填的是 `Obfuscation[(Size+i)%16] ^ 0xFF`，不是真 CRC。

### 2.2 对照表：ESP32 侧 ↔ 经典固件侧

| 功能 | ESP32 命令 | 固件函数 | 混淆表 | CRC | 状态 |
|---|---|---|---|---|---|
| 组帧/解帧 | `uvk5_build_frame` / `uvk5_parser_feed` | `SendReply` / `UART_CheckCommand` | 同一张 16B 表 | 同一 XMODEM | ✓ 逐字节一致 |
| 会话 | 0x0514 `hello()` | `CMD_0514` | — | — | ✓ |
| 按键/PTT | 0x0801 `send_key()` | `CMD_0801`→`gSimulateKey/gSimulateHold` | — | — | ✓ |
| 抓屏 | 0x0803 `grab_screen()` | `CMD_0803`（增量改制版） | — | — | ✓ 需特定固件 |
| 读寄存器 | 0x0851 `read_reg()` | `CMD_0851` | — | — | ✓ |
| RSSI | 0x0527 `read_rssi()` | `CMD_0527` | — | — | ✓ |
| 设频 | 0x0873 `set_vfo()` | **经典固件里是背光，不支持** | — | — | ✗ 仅 V3 |

**结论**：所谓"对标 QuanshengDock"，本质就是 ESP32 侧的 `uvk5_proto.*` 完整复刻了经典 DOCK 固件的帧协议（混淆表/CRC/命令码/参数布局），所以两者的字节流可以互通。

---

## 3. V3 平台能不能自己建 CAT？（重点）

### 3.1 V3 固件现状（实证：`armel/uv-k1-k5v3-firmware-custom`）

V3 = UV-K1 / UV-K5 V3 / K6 V3，MCU 是 **PY32F071**（不是经典版的 DP32G030/STM32 生态）。我通读了它的 `App/app/uart.c`（1624 行）和 `App/k5viewer.c`（416 行）：

**① 协议底座和经典完全一样**：

```c
// App/app/uart.c 第 186 行 —— 同一张混淆表
static const uint8_t Obfuscation[16] =
{ 0x16, 0x6C, 0x14, 0xE6, 0x2E, 0x91, 0x0D, 0x40,
  0x21, 0x35, 0xD5, 0x40, 0x13, 0x03, 0xE9, 0x80 };
// 第 294/310 行 —— 同样的帧头 0xCDAB / 帧尾 0xBADC
```

**② V3 已实现的命令（第 927-1605 行 switch）**：

```
0x0514/051B/051D  会话 + EEPROM
0x0527/0529       RSSI + ADC（需 ENABLE_EXTRA_UART_CMD）
0x05DD            reset
0x0601/0602       读/写 BK4819 寄存器（需 ENABLE_UART_RW_BK_REGS）
0x0720~0x0760     F4HWN 多启动槽/外置 Flash 管理（私有扩展）
```

**③ V3 完全没实现的经典 DOCK 命令**——全文搜 `0x0801/0x0803/0x0850/0x0851/0x0860/0x0861/0x0870/0x0872/0x0888`、`gSimulateKey`、`CMD_0801/0803`：**零命中**。

也就是说，V3 固件的串口**能收命令、能回帧、混淆 CRC 都对**，但**没有"模拟按键"和"屏幕转储"这两个 CAT 核心命令的处理函数**。

**④ V3 有自己的屏幕镜像——K5Viewer 私有协议（`App/k5viewer.c`）**：

- 走 `ENABLE_UART`（K 头串口）或 `ENABLE_USB`（USB-C CDC）发送
- 帧格式完全不同：8 字节分块 + FNV-1a 16 位哈希 + `0xF0` marker 标记，差分增量
- 功能等价于经典的 0x0803，但**字节流不兼容**
- 由 `ENABLE_FEAT_F4HWN_K5VIEWER` 开关控制
- 有 `K5VIEWER_ParseInput()` 做保活握手

### 3.2 结论：能不能自己建 CAT？——**能，而且要分两种情况**

你的判断是对的："V3 只是不支持传统版本"。**V3 的串口协议底座与经典完全一致**，缺的只是 DOCK 那组命令的处理函数。所以自建 CAT 有两条路：

#### 路径 A（推荐，改动小）：在 V3 固件里补上经典 DOCK 命令

因为帧解析、混淆、CRC、回复发送全都有了（`UART_HandleCommand`、`SendReply`），只需照着经典 `app/uart.c` 把缺失的 `case` 搬过来：

1. **模拟按键 0x0801**（**工作量最大的一项**）：把经典 `CMD_0801()`（见 2.1⑤）搬进 `App/app/uart.c`，在 switch 加 `case 0x0801`。但经核查，**V3 固件里根本没有 `gSimulateKey/gSimulateHold` 这两个全局变量**（在 `App/misc.c`、`App/app/uart.c`、`App/k5viewer.c`、`App/main.c`、`App/functions.c` 等文件中全文搜索零命中）——经典 DOCK 就是靠这两个变量把串口按键注入到固件按键系统的。所以 V3 要支持按键远控，**不只是加一个命令处理函数，还得先自己造一套按键注入机制**：仿照经典在 `misc.c` 加全局变量，并在 `App/driver/keyboard.c` 的按键扫描函数里读取它们、覆盖物理按键值。好消息是 V3 的按键枚举 `KEY_Code_e` 与经典完全一致（`KEY_0=0 ... KEY_PTT=16`，见 `App/driver/keyboard.h:24`），所以键值和 `uvk5_proto.h` 的 `UVK5_KEY_*` 直接对得上。
2. **屏幕转储 0x0803**：把显存按本项目的增量格式 `[Diff][byte][col][line]` 发出去。V3 的显存同样在 `gStatusLine`（1024 字节），可从 `k5viewer.c` 的差分逻辑改写。
3. **寄存器 0x0850/0851、全控 0x0870**：按需求搬，不是 WebUI 必需。
4. 编译开关：新增一个 `ENABLE_DOCK`，在 `CMakePresets.json` / `CMakeLists.txt` 里加（V3 用的是 CMake，不是经典 Makefile）。

**难点/风险（如实说明）**：
- PY32F071 的 Flash/RAM 比经典平台紧张，F4HWN Fusion 已塞得很满（多启动 + Overlay + 频谱），加代码可能需要关掉其他功能腾空间。
- **已核实**：V3 固件全文无 `gSimulateKey/gSimulateHold`，按键注入机制需自行新建（见路径 A 第 1 点），这是 V3 自建 CAT 最大的工作量所在。
- 0x0803 抓屏与 K5Viewer 会争用串口发送，需加互斥（经典项目里用 `_tlock` 解决，V3 里要重新设计）。
- 发射期间让出串口的保护逻辑（本项目 `app_core.cpp:289`）依然适用，否则会复现"按 PTT 不发射"。

#### 路径 B（改动大，但能复用 V3 原生能力）：让 ESP32 侧适配 K5Viewer 协议

不去改电台固件，而是改**本项目 ESP32 侧**，让它能解析 V3 的 K5Viewer 屏幕流 + 用 V3 已有的 0x0514/0x051B/0x0601 做控制：

- V3 的 `0x0601`（读寄存器）已经能实时读频率（REG_38/39），可替代设频反馈
- 按键控制没有现成命令（0x0801 缺失），仍需在 ESP32 侧想办法（比如走 EEPROM 写入改 VFO，但实时性差）
- 屏幕镜像可直接接 K5Viewer 流，但要新写解析器（FNV-1a + 分块），工作量不小

**这条路的结论**：屏幕能解决，但"按键/PTT 远控"没有现成命令，体验不完整。

### 3.3 给你的建议

| 目标 | 推荐做法 |
|---|---|
| 只要 K1/V3 能显示屏幕 + 调频 | 路径 B（适配 K5Viewer + 0x0601），不动电台固件，风险低 |
| 要 K1/V3 完整替代经典（含 PTT 远控） | 路径 A（给 V3 固件补 0x0801/0x0803），工作量大，需逐行核对 V3 按键系统 |
| 想省事 / 要稳定 | 用经典 UV-K5/K6 + LOSEHU DOCK 固件（本仓库已提供），即插即用、实机验证 |
| K1/V3 要完整功能且不想自己改 | **直接用本项目做好的 Dondji CAT 注入版**（见下方"后续落地"），免自己移植 |

> ⚠️ **如实标注**：路径 A/B 是本文写作时**从原版 V3 固件出发的方案分析**。已核实的事实（混淆表/帧头相同、0x0801/0x0803 缺失、无模拟按键全局变量）写进了正文；未核实的细节（CMake 里新增开关的具体写法、PTT 长按在 V3 按键系统里的挂载点、PY32F071 剩余 Flash/RAM 是否够）需在实际源码里逐行确认。

> ✅ **后续落地（2026-12-12）**：路径 A 已由本项目**实际完成**——在 Dondji v5.3.1 中文固件上补齐 `0x0801` 模拟按键（含按键注入机制与 5 秒 PTT 看门狗）和 `0x0803` 增量抓屏，产物为 `radio_firmware/Dondji_K1_V3/Dondji-v5.3.1-CAT注入.bin`。已 arm-none-eabi 编译通过并完成反汇编 / 混淆表 / 键值静态比对，ESP32 侧按命令集自动识别为经典 DOCK，音频 / PTT / 屏幕镜像全功能开放。**尚未实机验证**（作者无 K1 真机），所以 K5 / K6 / K1 三款虽都能用，K1/V3 这条线请按 `radio_firmware/Dondji_K1_V3/说明.md` 的风险提示谨慎上机。

---

## 4. 源码出处（可自行核对）

| 内容 | 来源 | 关键行 |
|---|---|---|
| ESP32 协议栈 | 本项目 `src/uvk5_proto.h/.cpp` | h:6-20,69-131；cpp:5-8,39-78,86-165 |
| ESP32 驱动层 | 本项目 `src/radio_driver.cpp` | 117-138,162-238,265-298,448-518 |
| 经典 DOCK 固件 | `github.com/nicsure/quansheng-dock-fw` → `app/uart.c` | 148-235,741-786,950-1135 |
| 经典 Makefile 开关 | 同上 → `Makefile` | 43,255-256,273-274 |
| losehu 固件 | `github.com/losehu/uv-k5-firmware-custom` → `app/uart.c` | 652-700（只有 0801，无 0803） |
| 增量屏幕改制 | `github.com/PvtTony/uv-k5-firmware-custom` + `uvk5-remote/comm.py` | comm.py:272-298 |
| V3 固件 | `github.com/armel/uv-k1-k5v3-firmware-custom` → `App/app/uart.c` | 186,294,310,905-1605 |
| V3 K5Viewer | 同上 → `App/k5viewer.c` | 100-165,262,360 |

> 说明：所有固件源码均为 GitHub 公开仓库，核对时间为 2026-12-11。固件版本迭代快，行号可能随版本漂移，但命令码与混淆表是协议常量，不会变。
