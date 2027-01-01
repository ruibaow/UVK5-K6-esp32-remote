#pragma once
#include <Arduino.h>
#include "uvk5_proto.h"

#define EEPROM_SIZE 0x2000u
#define CHANNEL_SIZE 16u
#define CHANNEL_COUNT 200u

// 固件类型 (自动探测)
enum uvk5_fw_t {
    UVK5_FW_NONE = 0,    // 未连上 / 无 DOCK
    UVK5_FW_CLASSIC = 1, // 经典 DOCK (nicsure / losehu / egzumer + ENABLE_DOCK)
    UVK5_FW_V3 = 2,      // UV-K5 V3 / K1 移植 (kbennett2000 / F4HWN Fusion dock)
};

// 会话 ID: 同一会话内所有命令共用。
// 采用 0x12345678 —— 两个参考项目 (QuanshengDock / uvk5-remote) 均用此值,
// 经典固件 CMD_0514 会把它写入电台侧 Timestamp, 而 CMD_051B/051D 会校验
// pCmd->Timestamp == Timestamp, 不匹配则静默丢弃 (表现为 EEPROM 读写全超时)。
#ifndef UVK5_SESSION_ID
#define UVK5_SESSION_ID 0x12345678u
#endif

// PTT 硬件引脚 (拉低 K 头 PTT 线发射)。默认 HIGH=发射(经 NPN 驱动)
#ifndef PTT_GPIO
#define PTT_GPIO 15
#endif
#ifndef PTT_ACTIVE_LEVEL
#define PTT_ACTIVE_LEVEL HIGH
#endif

// 信道结构 (UV-K5 EEPROM 常见布局; 名称区域待验证)
typedef struct {
    uint8_t  index;
    uint32_t freq_hz;
    int32_t  offset_hz;
    uint8_t  offset_dir;   // 0=+/-, 1=+rep, 2=-rep, 3=0
    uint8_t  step;
    uint8_t  tx_power;     // 0=low,1=mid,2=high
    bool     wide;
    uint8_t  scramble;
    uint8_t  bw;
    char     name[7];
} uvk5_channel_t;

// VFO 运行时状态 (经典固件经 EEPROM 读取, 只读)
// 地址/布局来自 LoseHu settings.c:
//   0x0E70[1]=SQUELCH(0-9)      0x0E78[2]=CROSS_BAND(0-2) [4]=DUAL_WATCH(0-2)
//   0x0EA8[3]=TX_VFO(0/1)
//   0x0E80[0]=ScreenChannel[0] [3]=ScreenChannel[1]  [2]/[5]=FreqChannel  [1]/[4]=MrChannel
//   频率槽 (radio.c:219): 信道模式(ch<=199) base=ch*16;
//                          频率模式(ch>=200) base=0x0C80+(ch-200)*32+VFO*16; [0:4]=freq(10Hz)
typedef struct {
    uint32_t freq_a_hz;    // VFO A 频率
    uint32_t freq_b_hz;    // VFO B 频率
    uint8_t  vfo;          // 当前 RX_VFO (0/1, 按 radio.c:541 算出)
    uint8_t  tx_vfo;       // EEPROM 原始 TX_VFO
    uint8_t  dual_watch;   // 0=off 1=CHAN_A 2=CHAN_B
    uint8_t  cross_band;   // 0=off 1=A 2=B
    uint8_t  squelch;      // 0-9
    bool     valid;
} uvk5_vfo_state_t;

class RadioDriver {
public:
    RadioDriver();

    // 打开串口 + 初始化 PTT GPIO
    bool begin(uint32_t baud = UVK5_PROTO_BAUD);
    void end();

    bool is_ready();            // 串口已打开 (不管固件是否识别)
    bool is_connected();        // 已连上且固件类型已识别
    // [v1.123] OTA 全局静默: 让 uvk5_rx / uvk5_ptt / uvk5_key 三个任务空转,
    // 彻底停止串口收发与 CAT 事务, 避免 Flash 擦写期间并发踩踏 _tlock。
    void set_quiet(bool on);

    // [v1.128] 电台烧录透传桥: 暴露底层 UART2 句柄, 供 USB CDC <-> 电台 K 头
    // 双向转发 (Bootloader 刷机), 仅在显式开启透传时由桥接任务独占使用。
    HardwareSerial *uart() { return _serial; }

    // ---- 会话 / 探测 ----
    bool hello();                       // 0x0514 会话初始化 (经典固件必需)
    bool probe(uint16_t reg = 0x30, uint16_t *val = nullptr); // 0x0851 活性探测
    int  detect_firmware();             // 返回 uvk5_fw_t
    int  fw_level();                    // 缓存的固件类型

    // ---- 底层收发 ----
    // 发送命令 (不等回复)。paced=true 时按 CAT_CMD_GAP_MS 与上一帧保持最小间隔
    // (对齐 PvtTony/uvk5-remote comm.py:send_command 的 await asyncio.sleep(0.1));
    // PTT 维持帧 (50ms 重发, 对齐 QuanshengDock PTT.cs) 传 paced=false。
    bool send(uint16_t opcode, const uint8_t *params, size_t len, bool paced = true);
    // 发送命令并等待指定回复码 (返回回复帧)
    bool transact(uint16_t opcode, const uint8_t *params, size_t len,
                  uint16_t rep_opcode, uvk5_frame_t *rep, uint32_t timeout_ms = 500,
                  uint8_t tries = 1);

    // ---- BK4819 寄存器 ----
    bool read_reg(uint16_t reg, uint16_t *val);          // 0x0851
    bool write_reg(uint16_t reg, uint16_t val);          // 0x0850
    bool enter_hw_control();                             // 0x0870
    bool exit_hw_control();                              // 0x0871

    // ---- 发射 / 按键 ----
    // 方案 A: 经典 DOCK 用串口 CAT 按键模拟 PTT (不接物理 PTT 线);
    //         其它/未识别固件回退到物理 PTT GPIO (PTT_GPIO)
    bool set_ptt(bool tx);
    // 0x0801 模拟按键 (经典/V3 通用)。默认 click=true: 置 bit5 单帧自释放
    // (上游 CMD_0801: gSimulateHold=KEY_INVALID, gSimulateKey 经 6 次轮询自清),
    // 普通键不需要、也不应再补 19; PTT/清键用 click=false + paced=false。
    bool send_key(uint8_t key, bool click = true, bool paced = true);
    // 按键入队 (WS 调用): 由 key_task 串行 + 定速发送。
    // 快速连按时排队而不是丢弃, 并保证每次"按下"在电台上可见 (见 key_task 注释)。
    bool post_key(uint8_t key);
    // 按键活跃度 (供 screen_task 让路): 队列非空或最近一次按键入队/写出的时刻。
    // 连按时抓屏必须让位于按键, 否则 0x0803 占住 100ms CAT 节拍和电台关中断
    // 发送窗口, 会把后续按键层层拖慢 (实测可达 ~1s, 表现为"当次没反应")。
    bool key_queue_busy() const { return _key_q && uxQueueMessagesWaiting(_key_q) > 0; }
    uint32_t last_key_activity_ms() const { return _last_key_activity_ms; }
    // PTT 前后 window_ms 内禁止 0x0803 抓屏: 全量屏帧最长 ~840ms 关中断发送,
    // 会把 key16/key19 吞掉或延迟到松手之后 -> "按下不 PTT、松手才 PTT"。
    bool ptt_recent(uint32_t window_ms) const {
        return _last_ptt_ms && (int32_t)(millis() - _last_ptt_ms) < (int32_t)window_ms;
    }
    // [v1.140] 当前 PTT 维持态 (供释放确认补发判断是否有新的按下)
    bool ptt_on() const { return _ptt_on; }
    // 立即清掉电台侧 gSimulateHold/gSimulateKey (WSS 断链 / OTA / 急停兜底)。
    void cancel_held_key();

    // ---- 频率 / 调制 ----
    bool set_vfo(uint32_t rx_hz, uint32_t offset_hz, uint16_t ctcss_tenths,
                 uint8_t dir, bool narrow, uint8_t power);   // V3 0x0873
    bool set_frequency(uint32_t freq_hz);                // 便捷入口
    bool set_modulation(uint8_t mod);                    // 经典 0x0872 / V3 0x0877

    // ---- 状态 ----
    bool read_rssi(uint16_t *rssi);                      // 0x0527 -> 0x0528
    bool read_battery_mv(uint16_t *mv);                  // 0x0529 -> 0x052A
    bool read_adc(uint8_t ch, uint16_t *raw);            // 兼容占位 (返回 false)

    // ---- 屏幕转储 (经典固件 0x0803, 参考 PvtTony/uvk5-remote GetScreen) ----
    // diff=false 全量 (电台只发非零列), diff=true 增量 (只发与上次不同的列,
    // 固件侧按列对比 gUVK5_LastFrame 缓存)。回包在 rx_task 内即时解码进 _lcd。
    // 该命令不会触发固件的 6 秒 PTT 屏蔽倒计时 (0x0514/051B 等 EEPROM 命令才会)。
    // 注意: 固件侧差分基线会被任何一次 0x0514(hello) 清空 (B3 app/uart.c:281-282),
    // 置位后 grab_screen 会强制走 Diff=0 重建, 避免 Diff=1 退化成全列最大帧。
    bool grab_screen(bool diff = false);
    bool screen_baseline_lost() const { return _screen_baseline_lost; }
    // 刚收到的一帧是否是 "Diff=1 且 0 列变化" (空差分)。
    // B3 固件 APP_TimeSlice10ms 顺序是: 处理 UART(含 0x0803) -> GUI_DisplayScreen()
    // -> UI_DisplayStatus() -> CheckKeys() (app/app.c:1120,1141,1147,1255):
    // 按键在上一时片末尾才改状态并置重绘标志, 下一时片开头的 0x0803 会拿到重绘前的
    // 旧显存 (空差分)。screen_task 收到空差分后需要短延迟重抓一次才能拿到新画面。
    bool screen_last_empty() const { return _screen_last_diff != 0 && _screen_last_cols == 0; }
    uint32_t screen_seq() const;                          // 每收到一个屏幕帧 +1
    size_t  screen_snapshot(uint8_t *out, size_t cap);    // 拷出 8×128 原始行缓存

    // ---- EEPROM / 信道 ----
    bool read_eeprom(uint16_t addr, uint8_t *out, size_t len);
    bool read_bk4819_reg(uint8_t reg, uint16_t *val);    // 0x0601 (LoseHu 实时寄存器读)
    bool write_eeprom(uint16_t addr, const uint8_t *data, size_t len);
    bool read_channel(uint8_t index, uvk5_channel_t *ch);
    bool write_channel(const uvk5_channel_t *ch);

    // ---- VFO 状态 (经典固件, 只读) ----
    // 读双 VFO 频率 / 当前活动 VFO / 双守 / 交叉信道 / 静噪
    bool read_vfo_state(uvk5_vfo_state_t *st);

    // ---- 协议不支持的控制 (占位, 保持接口兼容) ----
    bool set_squelch(uint8_t level);
    bool set_volume(uint8_t level);
    bool set_filter(bool narrow);

    const char *last_error();

private:
    HardwareSerial *_serial;
    uint32_t _baud;
    volatile bool _ready;
    volatile bool _ota_quiet;   // [v1.123] OTA 全局静默
    char _err[128];
    uvk5_parser_t _parser;
    uint32_t _session;
    int _fw;
    volatile bool _ptt_on = false;

    // FreeRTOS
    QueueHandle_t _rx_queue;
    SemaphoreHandle_t _wlock;    // 串口写锁: 只包住 write+flush (毫秒级, 任何任务可快速拿到)
    SemaphoreHandle_t _gap_lock; // 命令节奏锁: 串行化"等待间隔+写帧", 保证普通 CAT 帧 >=100ms
    SemaphoreHandle_t _tlock;    // 事务锁: 串行化完整 transact (写+等回包), 防回包互串
    SemaphoreHandle_t _pttlock;  // PTT 串行锁: 序列化 ptt_task 的 16 维持帧与 set_ptt 的按下/释放, 防 16 落到 19 之后
    uint32_t _last_cat_ms;       // 上一帧 paced CAT 命令时刻 (unpaced 的 PTT/清键帧不更新)
    volatile uint32_t _key_in;      // 诊断计数: post_key 入队成功
    volatile uint32_t _key_qdrop;   // 诊断计数: 队列满替换旧键
    volatile uint32_t _key_tx;      // 诊断计数: key_task 按下帧 0x0801 写成功
    volatile uint32_t _key_txfail;  // 诊断计数: 按下帧写失败
    volatile uint32_t _last_key_activity_ms = 0;  // 最近一次按键入队/写出的时刻 (screen_task 让路)
    volatile uint32_t _last_ptt_ms = 0;           // 最近一次 PTT 按下/松开的时刻 (screen_task 避让)
    QueueHandle_t _key_q;        // 按键事件队列 (uint8_t 键码; 19=释放, key_task 消费)
    TaskHandle_t _rx_task;
    TaskHandle_t _ptt_task;
    TaskHandle_t _key_task;

    static void rx_task_entry(void *arg);
    void rx_task();

    static void ptt_task_entry(void *arg);
    void ptt_task();     // 发射期间每 50ms 重发 KEY_PTT, 提高抗丢帧

    static void key_task_entry(void *arg);
    void key_task();     // 按键串行化 + 最小间隔, 快速连按排队不丢失

    bool send_raw(const uint8_t *frame, size_t n, bool paced);
    bool wait_frame(uint16_t opcode, uvk5_frame_t *out, uint32_t timeout_ms);
    void drain(void);
    void send_hello_ff();   // 0x0514 会话保活 (发后不等回包, 参考 QuanshengDock SendHello)

    // LCD 行缓存: [0]=状态栏行, [1..7]=帧缓冲行 (8 行 × 128 字节 = 128×64 像素)。
    // 每字节 = 同一列上 8 个垂直像素, bit0 对应最上方 (与固件 st7565 布局一致)。
    uint8_t  _lcd[8 * 128];
    volatile uint32_t _screen_seq;
    SemaphoreHandle_t _screen_sem;   // 屏幕帧到达信号 (rx_task -> grab_screen)
    volatile bool _screen_baseline_lost = false;  // 发过 0x0514: 固件差分基线已清空
    volatile bool _screen_inflight = false;       // 0x0803 已写出、回复未收完 (此间电台关中断发送, 按键会丢)
    uint8_t  _screen_last_diff = 0;               // 最近一帧的 Diff 字节 (0=全量, 1=差分)
    uint16_t _screen_last_cols = 0;               // 最近一帧包含的列数 (三元组个数)
    void handle_screen_frame(const uint8_t *data, size_t len); // 仅 rx_task 调用
};

extern RadioDriver radio;
