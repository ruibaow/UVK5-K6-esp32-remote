#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/*
 * 真实 UV-K5 / Quansheng Dock 串口协议 (与官方固件逐字节兼容)
 *
 * 线格式:
 *   AB CD | Size:u16 LE | obf(payload[Size] + CRC:u16 LE) | DC BA
 *   payload = opcode:u16 LE + param_len:u16 LE + params
 *   Size    = 4 + param_len                              (即 payload 字节数)
 *   整帧长度 = Size + 8
 *
 * 混淆: 16 字节循环 XOR, 对 payload 和其后的 2 字节 CRC 一起做, 索引从 payload 首字节起 0。
 * CRC : CRC-16/XMODEM (poly 0x1021, init 0x0000, 无反射/无末异或), 只对明文 payload 计算。
 *
 * 重要: 主机发出的命令必须带真实 CRC (固件校验, 错则静默丢弃);
 *       电台回复的 CRC 槽位是假的 (经典固件为 obf(0xFFFF) 填充), 解析时不要校验 CRC。
 */

#define UVK5_FRAME_MAX_PARAMS 254u
#define UVK5_FRAME_MAX_WIRE   (8u + 4u + UVK5_FRAME_MAX_PARAMS)

// 0x0803 屏幕转储回包 (PvtTony/uv-k5-remote 式被动位图, 见 app/uart.c CMD_0803):
//   线格式 Size = [opcode:u16][plen:u16][Diff:u8] + N×[byte][col][line]
//   固件在无基线 (Diff=1 且 gUVK5_HaveLast=false) 时连 0 值列也发:
//   最坏 N = 8×128 = 1024 → Size = 5 + 3072 = 3077, 整帧 = Size + 8 = 3085。
//   UVK5_SCREEN_MAX_PARAMS 是 Size 的上限 (不是 param_len); 解析器按整帧扩容。
#define UVK5_SCREEN_MAX_PARAMS 3077u
#define UVK5_PARSER_BUF_LEN    (8u + UVK5_SCREEN_MAX_PARAMS)

// 编译期校验: 最坏 0x0803 整帧必须能完整放入解析缓冲 (曾少 1 字节被静默丢帧)。
#if defined(__cplusplus) && __cplusplus >= 201103L
static_assert(UVK5_PARSER_BUF_LEN >= 8u + 5u + 8u * 128u * 3u,
              "UVK5_PARSER_BUF_LEN < max 0x0803 frame");
#endif

#ifdef __cplusplus
extern "C" {
#endif

// 16 字节混淆表
extern const uint8_t uvk5_obf[16];

// CRC-16/XMODEM
uint16_t uvk5_crc16_xmodem(const uint8_t *data, size_t len);

// 构建整帧。成功返回写入 out 的字节数, 失败返回 0。
size_t uvk5_build_frame(uint16_t opcode, const uint8_t *params, size_t param_len,
                        uint8_t *out, size_t out_size);

// 解析出的命令 / 回复
typedef struct {
    uint16_t opcode;
    uint16_t param_len;
    uint8_t  params[UVK5_FRAME_MAX_PARAMS];
    // 0x0803 屏幕转储专用: 载荷可超过 UVK5_FRAME_MAX_PARAMS, 数据留在
    // 解析器缓冲内, 通过 ext 指针访问 (布局: [Diff:u8][[byte][col][line]×N])。
    // 调用方必须在解析器收到下一个字节前处理完毕 (rx_task 内即时消费)。
    const uint8_t *ext;
    uint16_t ext_len;
    bool     valid;
} uvk5_frame_t;

// 上游 QuanshengDock 原生 UI 元素事件帧 (nicsure/quansheng-dock-fw app/uart.c:894):
//   0xB5 | type | val1 | val2 | val3 | len | data[len]
//   type 6 (状态行) / 8 (S表) / 10 (DTMF) 无 data 字节; 其余按 len 携带。
typedef struct {
    uint8_t type;
    uint8_t val1;
    uint8_t val2;
    uint8_t val3;
    uint8_t len;
    uint8_t data[64];
    bool    valid;
} uvk5_ui_frame_t;

// 流式解析器
typedef struct {
    uint8_t buf[UVK5_PARSER_BUF_LEN];
    size_t  pos;      // 已收集字节数
    size_t  need;     // 确定 Size 后的整帧长度 (Size+8)
    uint8_t sync;     // 0=期待AB,1=期待CD,2=Size低,3=Size高,4=收集中
    uint8_t ui_sync;  // 0=标准帧; 1..5=0xB5 UI头; 6=UI data
} uvk5_parser_t;

void uvk5_parser_reset(uvk5_parser_t *p);
// 喂入一个字节; 解析出完整帧时返回 true 并填充 frame(此时 frame->valid=true)
bool uvk5_parser_feed(uvk5_parser_t *p, uint8_t byte, uvk5_frame_t *frame);
// 同上, 额外解析上游 0xB5 UI 事件帧到 ui (ui 可为 NULL);
// 标准帧返回 true, UI 帧返回 false 且 ui->valid=true。
bool uvk5_parser_feed_ui(uvk5_parser_t *p, uint8_t byte,
                         uvk5_frame_t *frame, uvk5_ui_frame_t *ui);

/* ================= 命令码 (opcode) ================= */

// 会话 / 通用 (经典与 V3 均支持)
enum {
    UVK5_CMD_HELLO        = 0x0514, // 会话初始化; 回复 0x0515(版本)
    UVK5_CMD_EEPROM_READ  = 0x051B, // 回复 0x051C
    UVK5_CMD_EEPROM_WRITE = 0x051D,
    UVK5_CMD_RSSI         = 0x0527, // 回复 0x0528
    UVK5_CMD_ADC          = 0x0529, // 回复 0x052A
    UVK5_CMD_LOCK         = 0x052D, // 回复 0x052E
    // 0x052F: 关双守/交叉/DTMF/频偏并写 Timestamp、发版本、关背光 (上游 CMD_052F,
    // 不是"第二个 hello"; QuanshengDock 主机从不调用)。仅留定义, 本机未使用。
    UVK5_CMD_052F         = 0x052F,
    // LoseHu(本机): 读 BK4819 寄存器 (ENABLE_UART_RW_BK_REGS), 回复同 0x0601
    // 请求 [reg:u8] -> 回复 [reg:u8][value:u16]。无会话要求, 可实时读频率 (REG_38/39, 10Hz 单位)
    UVK5_CMD_BK_READ_LH   = 0x0601,

    // Dock 命令
    UVK5_CMD_KEY          = 0x0801, // 模拟按键 (经典)
    UVK5_CMD_SCREEN       = 0x0803, // 屏幕转储 (经典; 按 PvtTony 模式按需被动拉取差分)
    UVK5_CMD_SCAN         = 0x0808, // 扫描 (经典)
    UVK5_CMD_REG_WRITE    = 0x0850, // 写 BK4819 寄存器 (经典+V3)
    UVK5_CMD_REG_READ     = 0x0851, // 读 BK4819 寄存器 (经典+V3) 回复 0x0951
    UVK5_CMD_GPIO_WRITE   = 0x0860, // 写 GPIO 位 (经典)
    UVK5_CMD_GPIO_READ    = 0x0861, // 读 GPIO 位 (经典) 回复 0x0961
    UVK5_CMD_HW_ENTER     = 0x0870, // 进入全控 (经典+V3)
    UVK5_CMD_HW_EXIT      = 0x0871, // 退出全控 (经典+V3)
    // 0x0872 经典=设置调制; 0x0873 经典=背光开(仅全控内), V3=设置VFO
    UVK5_CMD_SET_MOD_CLS  = 0x0872, // 经典: 设置调制
    UVK5_CMD_JETSCAN      = 0x0888, // 喷射扫描 (经典)

    // V3 扩展 (kbennett2000 / F4HWN Fusion dock)
    UVK5_CMD_SET_VFO      = 0x0873, // 设置 VFO  -> 0x0874 (必定回复)
    UVK5_CMD_SET_MOD_V3   = 0x0877, // 设置调制  -> 0x0878 (必定回复)
    UVK5_CMD_SET_FM       = 0x0879, // 广播FM    -> 0x087A (必定回复)

    // 回复码
    UVK5_REP_HELLO        = 0x0515,
    UVK5_REP_EEPROM_READ  = 0x051C,
    UVK5_REP_EEPROM_WRITE = 0x051E,
    UVK5_REP_RSSI         = 0x0528,
    UVK5_REP_ADC          = 0x052A,
    UVK5_REP_LOCK         = 0x052E,
    UVK5_REP_REG          = 0x0951,
    UVK5_REP_GPIO         = 0x0961,
    UVK5_REP_SET_VFO      = 0x0874,
    UVK5_REP_SET_MOD_V3   = 0x0878,
    UVK5_REP_SET_FM       = 0x087A,
};

// 电台 0xB5 type 6 状态推包映射出的静噪/接收真值 (无自造 CAT 命令)
enum {
    UVK5_SQ_SQUELCH_OPEN = 0x01, // val2 bit6: g_SquelchLost 静噪打开(有信号)
    UVK5_SQ_MONITOR      = 0x02, // 保留: 强制监听(静噪开)
    UVK5_SQ_FM           = 0x04, // val1 bit5: gFmRadioMode 广播FM(不走BK4819静噪)
    UVK5_SQ_RX_ACTIVE    = 0x08, // val2 bit7: gRxReceptionMode != RX_MODE_NONE
};

// 经典按键码 (对应固件 driver/keyboard.h 的 KEY_Code_e)
enum {
    UVK5_KEY_0 = 0, UVK5_KEY_1, UVK5_KEY_2, UVK5_KEY_3, UVK5_KEY_4,
    UVK5_KEY_5, UVK5_KEY_6, UVK5_KEY_7, UVK5_KEY_8, UVK5_KEY_9,
    UVK5_KEY_MENU, UVK5_KEY_UP, UVK5_KEY_DOWN, UVK5_KEY_EXIT,
    UVK5_KEY_STAR, UVK5_KEY_F, UVK5_KEY_PTT, UVK5_KEY_SIDE2,
    UVK5_KEY_SIDE1, UVK5_KEY_INVALID
};

// 上游 nicsure/quansheng-dock-fw app/uart.c:681 CMD_0801:
//   const bool click = pCmd->Key & 32;
//   gSimulateHold = click ? KEY_INVALID : key;
// 即 0x0801 的 bit5 是"单帧自释放"位: 普通键带上此位后无需释放帧,
// 丢帧最多表现为"本次没按上", 不会变成永久卡键。PTT 保持 hold 语义不加此位。
#define UVK5_KEY_CLICK 0x20

// 调制 (V3 线上值; 经典 0x0872 用固件枚举)
enum { UVK5_MOD_FM = 0, UVK5_MOD_AM = 1 };
// 0x0873 偏移方向
enum { UVK5_DIR_SIMPLEX = 0, UVK5_DIR_UP = 1, UVK5_DIR_DOWN = 2 };
// 0x0873 功率
enum { UVK5_PWR_LOW = 0, UVK5_PWR_MID = 1, UVK5_PWR_HIGH = 2 };

/* ================= 载荷构建助手 ================= */

// 0x0873 set VFO: 13 字节参数
size_t uvk5_params_set_vfo(uint8_t *out, size_t cap,
                           uint32_t rx_hz, uint32_t offset_hz,
                           uint16_t ctcss_tenths, uint8_t dir,
                           uint8_t narrow, uint8_t power);

// 0x0851 读一个寄存器: [count=1][reg]
size_t uvk5_params_read_reg(uint8_t *out, size_t cap, uint16_t reg);
// 0x0850 写一个寄存器: [count=1][reg][value]
size_t uvk5_params_write_reg(uint8_t *out, size_t cap, uint16_t reg, uint16_t val);

// 0x0801 模拟按键: [key][pad][timestamp:u32]
size_t uvk5_params_key(uint8_t *out, size_t cap, uint8_t key, uint32_t session);

// 0x051B 读 EEPROM: [offset:u16][size:u8][pad:u8][timestamp:u32]
size_t uvk5_params_eeprom_read(uint8_t *out, size_t cap,
                               uint16_t offset, uint8_t size, uint32_t session);

// 0x051D 写 EEPROM: [offset:u16][size:u8][allowPwd:u8][timestamp:u32][data...]
size_t uvk5_params_eeprom_write(uint8_t *out, size_t cap,
                                uint16_t offset, const uint8_t *data, size_t len,
                                uint32_t session);

// 0x0514 会话初始化: [timestamp:u32]
size_t uvk5_params_hello(uint8_t *out, size_t cap, uint32_t session);

#ifdef __cplusplus
}
#endif
