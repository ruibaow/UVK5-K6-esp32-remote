#include "radio_driver.h"
#include "app_core.h"
#include "task_psram.h"

#ifndef RADIO_UART_RX
#define RADIO_UART_RX 4
#endif
#ifndef RADIO_UART_TX
#define RADIO_UART_TX 5
#endif

// 按键节奏 (对齐 nicsure/quansheng-dock-fw CMD_0801 + KEYBOARD_Poll):
//   普通键一律置 UVK5_KEY_CLICK (0x20), 电台 gSimulateHold = KEY_INVALID,
//   gSimulateKey 连续返回 6 次 (60ms) 后自动松开 —— 单帧自释放, 无释放帧可丢。
//   相邻两次按下间隔 >= KEY_MIN_GAP_MS (> 电台 60ms 自释放窗口), 保证两次按键
//   之间固件采到 INVALID, 快速连按不会被并成一次长按。
//   不再补发显式 19 (旧版 click + 200ms + 19 的混合语义): B3 固件的 19 会立刻清
//   gSimulateKey (app/uart.c:685-691), 而它回 0x0803 时整段关中断
//   (app.c:1120-1126, 最坏 ~0.8s), 排队的 19 会把还没采完的单击截断 -> 静默丢键。
//   上游参考 A/B 的 click 语义同样不需要释放帧。
//   PTT 是唯一 hold 语义键, 由 ptt_task 每 50ms 重发 16 + set_ptt(false)/断链
//   发 19 释放, 与上游 QuanshengDock/Serial/PTT.cs:309,318 一致。
#define KEY_MIN_GAP_MS  130
// 键帧写出后延迟多久请求一次 0x0803 差分抓屏 (由 key_task 在发送成功后调用
// app_screen_request_delta)。电台在下一个 10ms 时片处理 0x0801, 但改频类按键在
// 同一时片末尾 ProcessKey 里同步写 EEPROM (~200ms) 之后才重绘, 所以第一次抓屏
// 往往只拿到"空差分"(旧画面); app_core screen_task 收到空差分后 15ms 自动重抓,
// 不需要像参考 B 那样固定等 0.5s 才能看到新画面。这里取小值让非改频类按键
// (菜单/状态键, 不写 EEPROM) 尽快出图, 改频键由空差分重抓兜底。
#define KEY_SCREEN_DELAY_MS 80
// 对齐 PvtTony/uvk5-remote comm.py:send_command() 每条命令后 await asyncio.sleep(0.1):
// 38400 8N1 下给电台留出 100ms 命令处理/渲染窗口, 让 0x0801 按键与 0x0803 抓屏
// 不挤在一起。PTT 维持帧/释放帧/清键帧走 paced=false 不受此限。
#define CAT_CMD_GAP_MS  100

// [v1.148] CAT 任务统一最高应用优先级 (uvk5_rx/key/ptt 全绑 core0)。
// 上限说明: 仍低于 WiFi(23)/lwIP tcpip(18)/esp_timer(22) 等系统内部任务,
// 避免饿死网络栈; 高于本工程所有应用任务(音频活跃 9, WebRTC 5, 屏幕/轮询 1~2)。
// 保护: UART 写由 FreeRTOS mutex 保护(_wlock/_gap_lock/_tlock/_pttlock, 自带
// 优先级继承); PTT 16/19 帧走 paced=false 不受 100ms 节流, 且与维持帧共用
// _pttlock 保证 "16 在 19 之前" 不乱序; set_ptt 调用路径还会临时提级调用者。
#define RADIO_CAT_PRIO  10

RadioDriver radio;

RadioDriver::RadioDriver()
    : _serial(nullptr), _baud(38400), _ready(false), _ota_quiet(false),
      _session(UVK5_SESSION_ID), _fw(UVK5_FW_NONE), _ptt_on(false),
      _rx_queue(nullptr), _wlock(nullptr), _gap_lock(nullptr), _tlock(nullptr),
      _pttlock(nullptr),
      _last_cat_ms(0), _key_in(0), _key_qdrop(0), _key_tx(0), _key_txfail(0),
      _key_q(nullptr),
      _rx_task(nullptr), _ptt_task(nullptr), _key_task(nullptr) {
    _err[0] = 0;
    _screen_seq = 0;
    memset(_lcd, 0, sizeof(_lcd));
    uvk5_parser_reset(&_parser);
}

bool RadioDriver::begin(uint32_t baud) {
    _baud = baud;
    if (_serial) {
        _serial->end();
        delete _serial;
        _serial = nullptr;
    }
    _serial = new HardwareSerial(2);
    _serial->begin(_baud, SERIAL_8N1, RADIO_UART_RX, RADIO_UART_TX);

    // PTT GPIO (默认非发射: 高阻 INPUT, 由电台内部上拉复位)
    // 发射时按 PTT_ACTIVE_LEVEL 驱动:
    //   直连1k电阻接法  : PTT_ACTIVE_LEVEL=0 (LOW  拉低=发射)
    //   三极管/二极管接法: PTT_ACTIVE_LEVEL=1 (HIGH 导通拉低=发射)
    pinMode(PTT_GPIO, INPUT);
    _ptt_on = false;

    if (!_rx_queue) _rx_queue = xQueueCreate(8, sizeof(uvk5_frame_t));
    else            xQueueReset(_rx_queue);
    if (!_wlock) _wlock = xSemaphoreCreateMutex();
    if (!_gap_lock) _gap_lock = xSemaphoreCreateMutex();
    if (!_tlock) _tlock = xSemaphoreCreateMutex();
    if (!_pttlock) _pttlock = xSemaphoreCreateMutex();
    _last_cat_ms = millis();
    if (!_key_q) _key_q = xQueueCreate(32, sizeof(uint8_t));
    else xQueueReset(_key_q);
    if (!_screen_sem) {
        _screen_sem = xSemaphoreCreateBinary();
    } else {
        xSemaphoreTake(_screen_sem, 0);   // 清残留信号
    }
    // 资源必须齐全才置 _ready —— 曾因堆不足 xQueueCreate 返回 NULL 而不检查,
    // 首次 CAT 轮询 drain() 即 xQueueReceive(NULL) 断言 -> 重启循环
    if (!_rx_queue || !_wlock || !_gap_lock || !_tlock || !_pttlock || !_key_q || !_screen_sem) {
        Serial.println("[radio] 资源创建失败(堆不足), 未就绪");
        return false;
    }
    _ready = true;
    _fw = UVK5_FW_NONE;

    if (!_rx_task) {
        xTaskCreatePinnedPSRAM(rx_task_entry, "uvk5_rx", 4096, this, RADIO_CAT_PRIO, &_rx_task, 0);
    }
    if (!_ptt_task) {
        // [v1.148] CAT 最高应用优先级 10: 必须高于 core0 上的 screen(1)/ws_audio(1)/
        // 串口接收(3)/WSS连接(2)/轮询(2), 保证 50ms 维持帧与 19 释放帧不被饿死。
        xTaskCreatePinnedPSRAM(ptt_task_entry, "uvk5_ptt", 4096, this, RADIO_CAT_PRIO, &_ptt_task, 0);
    }
    if (!_key_task) {
        xTaskCreatePinnedPSRAM(key_task_entry, "uvk5_key", 3072, this, RADIO_CAT_PRIO, &_key_task, 0);
    }
    return true;
}

void RadioDriver::end() {
    _ready = false;
    if (_rx_task) {
        vTaskDelete(_rx_task);
        _rx_task = nullptr;
    }
    if (_ptt_task) {
        vTaskDelete(_ptt_task);
        _ptt_task = nullptr;
    }
    if (_key_task) {
        vTaskDelete(_key_task);
        _key_task = nullptr;
    }
    if (_serial) {
        _serial->end();
        delete _serial;
        _serial = nullptr;
    }
}

bool RadioDriver::is_ready() {
    return _ready && _serial;
}

bool RadioDriver::is_connected() {
    return _fw != UVK5_FW_NONE;
}

void RadioDriver::set_quiet(bool on) {
    _ota_quiet = on;
    if (on && _rx_queue) xQueueReset(_rx_queue);
}

void RadioDriver::rx_task_entry(void *arg) {
    static_cast<RadioDriver *>(arg)->rx_task();
}

void RadioDriver::rx_task() {
    uvk5_ui_frame_t ui = {};
    while (_ready) {
        if (_ota_quiet) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        if (_serial && _serial->available()) {
            uint8_t byte = (uint8_t)_serial->read();
            uvk5_frame_t frame;
            ui.valid = false;
            if (uvk5_parser_feed_ui(&_parser, byte, &frame, &ui)) {
                if (frame.opcode == UVK5_CMD_SCREEN) {
                    // 0x0803 屏幕帧: 载荷可能远超队列帧上限, 在此即时解码,
                    // 不入队 (ext 指针仅在下一次 feed 前有效)。
                    // B3/PvtTony 固件是被动应答 (只有 grab_screen 请求才有回包),
                    // 不做"电台主动推屏"标记 —— 曾因把每次应答当主动推屏, 自激
                    // 刷新 radio_pushing 门控, 导致新客户端最长 1s 拿不到基线。
                    const uint8_t *d = frame.ext ? frame.ext : frame.params;
                    size_t n = frame.ext ? frame.ext_len : frame.param_len;
                    handle_screen_frame(d, n);
                } else {
                    if (_rx_queue) xQueueSend(_rx_queue, &frame, 0);
                }
            } else if (ui.valid) {
                // 上游 QuanshengDock 0xB5 UI 事件帧: 直接推状态, 不进 _rx_queue、不拿 _tlock
                app_on_radio_ui_event(ui);
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    vTaskDelete(nullptr);
}

void RadioDriver::ptt_task_entry(void *arg) {
    static_cast<RadioDriver *>(arg)->ptt_task();
}

void RadioDriver::ptt_task() {
    // 经典 DOCK: 发射期间每 50ms 重发 KEY_PTT (=16), 与 nicsure 一致,
    // 防止单帧丢失导致无法起发。固件侧 gSimulateHold 会保持按下。
    while (_ready) {
        if (_ota_quiet) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        // 与 set_ptt(false) 的释放帧共用 _pttlock: 保证最后一帧 16 一定在 19 之前
        // 落盘, 不会出现"松开后 ptt_task 的 16 又盖住 19 -> 电台卡在发射"的反序。
        if (_ptt_on && _fw == UVK5_FW_CLASSIC && _pttlock &&
            xSemaphoreTake(_pttlock, pdMS_TO_TICKS(5)) == pdTRUE) {
            if (_ptt_on)
                send_key(UVK5_KEY_PTT, false, false);   // hold 语义, 不加 click; 50ms 维持帧不参与 100ms 节流
            xSemaphoreGive(_pttlock);
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    vTaskDelete(nullptr);
}

void RadioDriver::drain() {
    if (!_rx_queue) return;
    uvk5_frame_t tmp;
    while (xQueueReceive(_rx_queue, &tmp, 0) == pdTRUE) {}
}

// 写帧并维护 CAT 命令节奏。锁序固定: _tlock(仅 transact/grab_screen) -> _gap_lock -> _wlock。
// paced=true 的普通命令 (按键/屏幕/EEPROM) 之间至少间隔 CAT_CMD_GAP_MS;
// paced=false 的 PTT 维持帧/释放帧/清键帧只拿 _wlock, 不被 100ms 节流拖慢,
// 也**不刷新** _last_cat_ms —— 否则 50ms 一次的 PTT 维持帧会让普通命令永远等不到
// 100ms 空档 (发射期间按键被饿死), 松 PTT 的 19 也会被自己之前的 16 拖慢最多 100ms。
bool RadioDriver::send_raw(const uint8_t *frame, size_t n, bool paced) {
    if (_gap_lock && paced) xSemaphoreTake(_gap_lock, portMAX_DELAY);
    if (_gap_lock && paced) {
        uint32_t dt = millis() - _last_cat_ms;
        if (dt < CAT_CMD_GAP_MS)
            vTaskDelay(pdMS_TO_TICKS(CAT_CMD_GAP_MS - dt));
    }
    xSemaphoreTake(_wlock, portMAX_DELAY);
    _serial->write(frame, n);
    _serial->flush();
    if (paced) _last_cat_ms = millis();   // 只有普通命令占用 100ms 节拍
    xSemaphoreGive(_wlock);
    if (_gap_lock && paced) xSemaphoreGive(_gap_lock);
    return true;
}

bool RadioDriver::send(uint16_t opcode, const uint8_t *params, size_t len, bool paced) {
    if (!_ready || !_serial) {
        snprintf(_err, sizeof(_err), "串口未就绪");
        return false;
    }
    uint8_t frame[UVK5_FRAME_MAX_WIRE];
    size_t n = uvk5_build_frame(opcode, params, len, frame, sizeof(frame));
    if (!n) {
        snprintf(_err, sizeof(_err), "帧构建失败 op=0x%04X", opcode);
        return false;
    }
    return send_raw(frame, n, paced);
}

bool RadioDriver::wait_frame(uint16_t opcode, uvk5_frame_t *out, uint32_t timeout_ms) {
    if (!_rx_queue) return false;
    uint32_t deadline = millis() + timeout_ms;
    uvk5_frame_t frame;
    while (millis() < deadline) {
        if (xQueueReceive(_rx_queue, &frame, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (frame.opcode == opcode) {
                if (out) *out = frame;
                return true;
            }
            // 其它帧丢弃
        }
    }
    return false;
}

bool RadioDriver::transact(uint16_t opcode, const uint8_t *params, size_t len,
                           uint16_t rep_opcode, uvk5_frame_t *rep, uint32_t timeout_ms,
                           uint8_t tries) {
    if (!_ready || !_serial) {
        snprintf(_err, sizeof(_err), "串口未就绪");
        return false;
    }
    uint8_t frame[UVK5_FRAME_MAX_WIRE];
    size_t n = uvk5_build_frame(opcode, params, len, frame, sizeof(frame));
    if (!n) {
        snprintf(_err, sizeof(_err), "帧构建失败 op=0x%04X", opcode);
        return false;
    }
    if (tries == 0) tries = 1;
    // _tlock 串行化整个事务 (含等回包), 只在 transact 之间竞争 (当前仅轮询任务
    // 会 transact)。等回包期间不再持有写锁 —— 按键/PTT/其它 send() 只需等一次
    // 毫秒级写, 不再被 300~800ms 的回包超时卡住 (那正是 WS 命令"反应慢、
    // 连按时像被丢弃"的根因: async_tcp 任务被锁阻塞, 按键帧挤压成突发)。
    xSemaphoreTake(_tlock, portMAX_DELAY);
    bool success = false;
    for (uint8_t attempt = 0; attempt < tries; attempt++) {
        uint32_t t0 = millis();
        drain();
        send_raw(frame, n, true);
        bool ok = wait_frame(rep_opcode, rep, timeout_ms);
        if (ok) {
            if (attempt) Serial.printf("[uart] 重试成功 op=0x%04X (第%u次)\n",
                                       opcode, (unsigned)(attempt + 1));
            success = true;
            break;
        }
        Serial.printf("[uart] 无回包 op=0x%04X (%ums, 第%u/%u次)\n",
                      opcode, (unsigned)(millis() - t0),
                      (unsigned)(attempt + 1), (unsigned)tries);
    }
    xSemaphoreGive(_tlock);
    if (success) return true;
    snprintf(_err, sizeof(_err), "超时: op=0x%04X 期待 0x%04X", opcode, rep_opcode);
    return false;
}

/* ---------------- 会话 / 探测 ---------------- */

bool RadioDriver::hello() {
    uint8_t p[4];
    size_t n = uvk5_params_hello(p, sizeof(p), _session);
    uvk5_frame_t rep;
    // B3 CMD_0514 会清空固件侧 0x0803 差分基线 (gUVK5_HaveLast=false, app/uart.c:281);
    // 保守起见只要发出 0x0514 就标记基线失效, 下一次抓屏强制 Diff=0 重建。
    if (_ready && _serial) _screen_baseline_lost = true;
    return transact(UVK5_CMD_HELLO, p, n, UVK5_REP_HELLO, &rep, 800);
}

// 会话保活: 发一次 0x0514 但不等回包 (参考 QuanshengDock 的 SendHello —— 它也是
// 发完即走, 随后立刻发 EEPROM 命令)。经典固件 CMD_0514 会把 _session 写入电台侧
// Timestamp; CMD_051B/051D 校验 Timestamp 不符则静默丢弃。电台复位/失步后靠此自愈。
// 注意 (B3 固件 app/uart.c:271-282): 0x0514 还会清空 0x0803/0xB5 去重基线并续期
// 6 秒 SerialConfigInProgress, 因此只能用于连接/失败自愈, 不可每笔 EEPROM 都发。
void RadioDriver::send_hello_ff() {
    uint8_t p[4];
    size_t n = uvk5_params_hello(p, sizeof(p), _session);
    if (_ready && _serial) _screen_baseline_lost = true;
    send(UVK5_CMD_HELLO, p, n);
}

bool RadioDriver::probe(uint16_t reg, uint16_t *val) {
    uint16_t v;
    if (!read_reg(reg, &v)) return false;
    if (val) *val = v;
    return true;
}

int RadioDriver::detect_firmware() {
    _fw = UVK5_FW_NONE;
    if (!_ready) return _fw;

    // 1) 经典 DOCK: 0x0514 -> 0x0515 会话初始化
    //    nicsure / losehu / egzumer 的 ENABLE_DOCK 都支持, 优先探测
    //    (losehu/egzumer 不支持 0x0851 读寄存器, 故不能用它做首探测)
    //    上电初期首帧可能丢失, 重试几次
    for (int i = 0; i < 3; i++) {
        if (hello()) {
            _fw = UVK5_FW_CLASSIC;
            // 建链清键, 与上游 QuanshengDock/Serial/Comms.cs:118-120 逐字节一致:
            //   SendCommand(Packet.KeyPress, 13) -> 50ms -> SendCommand(Packet.KeyPress, 19)
            // 两帧必须 paced=false: 默认 paced 会把 50ms 拉成 2×100ms (上游无命令节拍)。
            send_key(UVK5_KEY_EXIT, false, false);
            vTaskDelay(pdMS_TO_TICKS(50));
            send_key(UVK5_KEY_INVALID, false, false);
            Serial.println("[radio] 建链清键 13->50ms->19 (对齐上游 Comms.cs)");
            return _fw;
        }
        vTaskDelay(pdMS_TO_TICKS(150));
    }

    // 2) 读寄存器活性探测 (nicsure 经典 / V3 都支持 0x0851)
    if (probe(0x30)) {
        _fw = UVK5_FW_CLASSIC;
        return _fw;
    }

    // 3) V3 移植: 空参数 0x0873 会回 0x0874 status
    uvk5_frame_t rep;
    if (transact(UVK5_CMD_SET_VFO, nullptr, 0, UVK5_REP_SET_VFO, &rep, 500)) {
        _fw = UVK5_FW_V3;
        return _fw;
    }

    if (_fw == UVK5_FW_NONE) {
        snprintf(_err, sizeof(_err), "无应答 (检查 K 头 TX/RX 与固件 DOCK)");
    }
    return _fw;
}

int RadioDriver::fw_level() { return _fw; }

/* ---------------- 寄存器 ---------------- */

bool RadioDriver::read_reg(uint16_t reg, uint16_t *val) {
    uint8_t p[4];
    size_t n = uvk5_params_read_reg(p, sizeof(p), reg);
    uvk5_frame_t rep;
    if (!transact(UVK5_CMD_REG_READ, p, n, UVK5_REP_REG, &rep, 500)) return false;
    if (rep.param_len < 4) return false;
    // [reg:u16][value:u16]
    uint16_t r = (uint16_t)(rep.params[0] | (rep.params[1] << 8));
    uint16_t v = (uint16_t)(rep.params[2] | (rep.params[3] << 8));
    if (r != reg) return false;
    if (val) *val = v;
    return true;
}

bool RadioDriver::write_reg(uint16_t reg, uint16_t val) {
    uint8_t p[6];
    size_t n = uvk5_params_write_reg(p, sizeof(p), reg, val);
    return send(UVK5_CMD_REG_WRITE, p, n);
}

bool RadioDriver::enter_hw_control() { return send(UVK5_CMD_HW_ENTER, nullptr, 0); }
bool RadioDriver::exit_hw_control()  { return send(UVK5_CMD_HW_EXIT, nullptr, 0); }

/* ---------------- 发射 / 按键 ---------------- */

bool RadioDriver::set_ptt(bool tx) {
    // 经典 DOCK (nicsure/egzumer/losehu) 与 V3 都用 0x0801 按键模拟 PTT:
    //   按下 = 16 (hold 语义, 不带 click), 随后 ptt_task 每 50ms 重发;
    //   松开 = 19 (KEY_INVALID), paced=false 立即发 —— 电台要尽快回 RX。
    //   对齐 QuanshengDock/Serial/PTT.cs:309,318 (DCD 一放开立即发 19)。
    // _pttlock 序列化按下/释放与 ptt_task 的 16 维持帧, 防止 16 落到 19 之后
    // 把电台重新按回发射 (hold 键没有自释放, 一旦反序会一直卡在 TX)。
    // [v1.148] CAT 优先保护: set_ptt 由低优先级 WSS 任务(core0 prio2)调用, 16/19
    // 双帧之间还有 10ms 休眠, 期间可能被别的任务抢占 -> 起发/回 RX 延迟。
    // 进入时把调用任务临时提到 CAT 最高应用优先级(10), 退出前恢复原优先级。
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    const UBaseType_t saved_prio = uxTaskPriorityGet(self);
    const bool raised = (saved_prio < RADIO_CAT_PRIO);
    if (raised) vTaskPrioritySet(self, RADIO_CAT_PRIO);
    if (_fw == UVK5_FW_CLASSIC || (_fw != UVK5_FW_NONE && _ready)) {
        if (_pttlock) xSemaphoreTake(_pttlock, portMAX_DELAY);
        _ptt_on = tx;
        _last_ptt_ms = millis();
        // 首帧连发 2 次 (间隔 10ms): 电台 38400bps 串口若正处于上一帧 0x0803
        // 尾段或 UART FIFO 抖动, 单帧容易被吞, 造成"按下没反应/延迟到松手才起发"。
        // 两帧同键同 hold 语义, 幂等安全; 松开发 2 帧 19 同理确保清掉 gSimulateHold。
        const uint8_t k = tx ? UVK5_KEY_PTT : UVK5_KEY_INVALID;
        send_key(k, false, false);
        vTaskDelay(pdMS_TO_TICKS(10));
        if (_ptt_on == tx) send_key(k, false, false);
        if (_pttlock) xSemaphoreGive(_pttlock);
        Serial.printf("[ptt] %s (CAT key %u, fw=%d)\n", tx ? "TX" : "RX",
                      (unsigned)k, (int)_fw);
        if (raised) vTaskPrioritySet(self, saved_prio);
        return true;
    }

    // 真正未识别固件时才回退物理 GPIO（方案A 一般走不到这里）
    if (tx) {
        pinMode(PTT_GPIO, OUTPUT);
        digitalWrite(PTT_GPIO, PTT_ACTIVE_LEVEL);
    } else {
        pinMode(PTT_GPIO, INPUT);
    }
    _ptt_on = tx;
    if (raised) vTaskPrioritySet(self, saved_prio);
    return true;
}

bool RadioDriver::send_key(uint8_t key, bool click, bool paced) {
    if (_fw == UVK5_FW_NONE || !_ready) {
        snprintf(_err, sizeof(_err), "未识别到 DOCK 固件或串口未就绪");
        return false;
    }
    // 经典 DOCK 家族（nicsure/egzumer/losehu）均使用 0x0801 CAT 按键格式。
    // bit5=click 是上游 CMD_0801 原生支持的单帧自释放, 普通键一律置位;
    // PTT 与 KEY_INVALID 不带此位, 保持 hold / 清键语义。
    // 注: 参考 A 主机发 2 字节 (Key,Pad), 参考 B 发 1 字节 (Key); 固件结构体是
    //     {Key,Pad,Timestamp:u32}, 本机按结构体补全 6 字节 (固件只读 Key)。
    uint8_t wire = key;
    if (click && key != UVK5_KEY_INVALID)
        wire |= UVK5_KEY_CLICK;
    // 电台回复 0x0803 时在关中断里逐字节阻塞发送 (app/uart.c UART_Send), 期间写入
    // 串口的按键帧会因 MCU 取不到 RX 数据而丢字节。典型差分包只有几十字节 (~16ms),
    // 但切菜单等大改动可达数百字节; 普通按键等这帧回复收完再写 (与 grab_screen
    // 超时一致, 最多 1.2s)。PTT 维持/释放帧 (paced=false) 不等, 保住 50ms 节拍。
    if (paced && _screen_inflight) {
        uint32_t t0 = millis();
        while (_screen_inflight && _ready &&
               (uint32_t)(millis() - t0) < 1200)
            vTaskDelay(pdMS_TO_TICKS(2));
    }
    uint8_t p[6];
    size_t n = uvk5_params_key(p, sizeof(p), wire, _session);
    return send(UVK5_CMD_KEY, p, n, paced);
}

bool RadioDriver::post_key(uint8_t key) {
    if (!_key_q || !_ready) return false;
    uint8_t k = key;
    if (xQueueSend(_key_q, &k, 0) != pdTRUE) {
        // 队列满 (远超人类连按速度才可能发生): 丢最旧保最新, 绝不阻塞 WS
        uint8_t drop;
        xQueueReceive(_key_q, &drop, 0);
        xQueueSend(_key_q, &k, 0);
        _key_qdrop++;
    }
    _key_in++;
    _last_key_activity_ms = millis();
    Serial.printf("[key] in k=%u n=%lu qdrop=%lu t=%lu\n", (unsigned)key,
                  (unsigned long)_key_in, (unsigned long)_key_qdrop,
                  (unsigned long)millis());
    return true;
}

void RadioDriver::cancel_held_key() {
    // 直发 KEY_INVALID (只拿毫秒级 _wlock), 不排 key_q: WSS 断链/OTA 急停时
    // 必须立即清掉电台侧 gSimulateKey/gSimulateHold 卡键。paced=false 不排队。
    // 同时在 _pttlock 内清 _ptt_on, 防止 ptt_task 50ms 后再发 16 把 19 盖掉。
    if (!_ready || _ota_quiet) return;
    if (_pttlock) xSemaphoreTake(_pttlock, portMAX_DELAY);
    _ptt_on = false;
    _last_ptt_ms = millis();
    send_key(UVK5_KEY_INVALID, false, false);
    if (_pttlock) xSemaphoreGive(_pttlock);
}

// 按键串行发送任务: 每个普通键只发一帧 0x0801 (key|CLICK, 6-poll 自释放),
// 不再等 200ms 补发 19 —— 两个参考主机都不用 "click+19" 组合, 而 B3 的 19
// 会立刻清 gSimulateKey (见文件头注释与审计报告 P0-3)。
// PTT (set_ptt/ptt_task) 直发 send_key(..., false), 不经过这里 (要求零延迟)。
void RadioDriver::key_task_entry(void *arg) {
    static_cast<RadioDriver *>(arg)->key_task();
}

void RadioDriver::key_task() {
    uint32_t last_press = 0;    // 最近一次按下帧的发送时刻
    while (_ready) {
        if (_ota_quiet) {
            xQueueReset(_key_q);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        uint8_t k;
        if (xQueueReceive(_key_q, &k, pdMS_TO_TICKS(20)) != pdTRUE) continue;
        if (k == UVK5_KEY_INVALID) {
            // 仅旧版前端 pointerup 仍可能发 19: click 单帧已自释放, 直接当清键处理
            cancel_held_key();
            continue;
        }
        uint32_t now = millis();
        uint32_t dt = now - last_press;
        if (last_press && dt < KEY_MIN_GAP_MS)
            vTaskDelay(pdMS_TO_TICKS(KEY_MIN_GAP_MS - dt));
        if (send_key(k, true)) {        // 单帧: click 位自释放 (gSimulateHold=INVALID)
            _key_tx++;
            last_press = millis();
            _last_key_activity_ms = last_press;
            Serial.printf("[key] tx k=%u n=%lu t=%lu\n", (unsigned)k,
                          (unsigned long)_key_tx, (unsigned long)millis());
            // 键真正发出后才安排一次差分抓屏 (参考 B: KeyPress -> sleep -> GetScreen(1));
            // 不能在 WS 收到命令时就算时刻 —— 按键要排队 + 等 CAT 节拍, 会抓早拿到旧画面。
            app_screen_request_delta(KEY_SCREEN_DELAY_MS);
        } else {
            _key_txfail++;
            Serial.printf("[key] txfail k=%u n=%lu t=%lu\n", (unsigned)k,
                          (unsigned long)_key_txfail, (unsigned long)millis());
        }
    }
    vTaskDelete(nullptr);
}

/* ---------------- 屏幕转储 (0x0803) ---------------- */

// 固件侧 (PvtTony/uvk5-remote 改制 LoseHu): 回包 = [Diff:u8] + N 组
// [byte][col][line], 每组覆盖 1 行带中同一列的 8 个垂直像素 (跳过全零列)。
// line 0 = gStatusLine (顶行), line 1..7 = gFrameBuffer[0..6]。
void RadioDriver::handle_screen_frame(const uint8_t *data, size_t len) {
    if (!data || len < 1) return;
    _screen_last_diff = data[0];
    _screen_last_cols = (len > 1) ? (uint16_t)((len - 1) / 3) : 0;
    if (data[0] == 0) memset(_lcd, 0, sizeof(_lcd));   // 全量帧: 先清屏再套用
    const uint8_t *g = data + 1;
    size_t n = (len - 1) / 3;
    for (size_t i = 0; i < n; i++) {
        uint8_t b   = g[i * 3 + 0];
        uint8_t col = g[i * 3 + 1];
        uint8_t line = g[i * 3 + 2];
        if (col < 128 && line < 8)
            _lcd[line * 128 + col] = b;
    }
    _screen_seq++;
    if (_screen_sem) xSemaphoreGive(_screen_sem);
}

bool RadioDriver::grab_screen(bool diff) {
    if (_fw != UVK5_FW_CLASSIC || !_ready || !_serial) {
        snprintf(_err, sizeof(_err), "屏幕转储仅支持经典 DOCK 固件");
        return false;
    }
    // 串行化"发命令+等回包"整个事务, 与 RSSI/电量 transact 互斥。
    // 否则抓屏等待期间 status_poll_task 发的 0x0527/0x0529 会和屏幕帧抢
    // 电台的串口响应, 造成偶发 "无回包 op=0x0529"。按键/PTT 走 _wlock
    // (毫秒级) 不受此锁阻塞, 不影响发射响应。
    xSemaphoreTake(_tlock, portMAX_DELAY);
    if (_screen_sem) {
        while (xSemaphoreTake(_screen_sem, 0) == pdTRUE) {}   // 清旧信号
    }
    // 固件差分基线已被 0x0514 清空时禁止 Diff=1: B3 build_screen_reply 在
    // gUVK5_HaveLast=false 且 Diff=1 时会把 1024 列原样全发 (最大 3077B, 38400
    // 下 ~0.8s, 且固件是在关中断里发完 → 期间到达的按键帧会溢出丢失)。
    if (_screen_baseline_lost) diff = false;
    uint8_t p = diff ? 1 : 0;
    _screen_inflight = true;
    bool ok = send(UVK5_CMD_SCREEN, &p, 1);
    // 屏幕帧由 rx_task 解码后给信号; 全量帧实测 267~840ms, 增量 ~16ms,
    // 超时 2s→1.2s: 超时过长会让 _tlock 与轮询/按键队列一起滞留。
    if (ok && _screen_sem &&
        xSemaphoreTake(_screen_sem, pdMS_TO_TICKS(1200)) != pdTRUE) {
        snprintf(_err, sizeof(_err), "屏幕转储超时");
        ok = false;
    }
    _screen_inflight = false;
    if (ok) _screen_baseline_lost = false;   // 收到一帧, 固件基线已与 _lcd 对齐
    xSemaphoreGive(_tlock);
    return ok;
}

uint32_t RadioDriver::screen_seq() const {
    return _screen_seq;
}

size_t RadioDriver::screen_snapshot(uint8_t *out, size_t cap) {
    if (!out || cap < sizeof(_lcd)) return 0;
    memcpy(out, _lcd, sizeof(_lcd));
    return sizeof(_lcd);
}

/* ---------------- 频率 / 调制 ---------------- */

bool RadioDriver::set_vfo(uint32_t rx_hz, uint32_t offset_hz, uint16_t ctcss_tenths,
                          uint8_t dir, bool narrow, uint8_t power) {
    if (_fw != UVK5_FW_V3) {
        snprintf(_err, sizeof(_err), "串口设频需 V3 固件 (0x0873); 经典固件请用硬件面板数字键");
        return false;
    }
    uint8_t p[13];
    size_t n = uvk5_params_set_vfo(p, sizeof(p), rx_hz, offset_hz, ctcss_tenths,
                                   dir, narrow ? 1 : 0, power);
    uvk5_frame_t rep;
    if (!transact(UVK5_CMD_SET_VFO, p, n, UVK5_REP_SET_VFO, &rep, 800)) return false;
    if (rep.param_len < 1 || rep.params[0] != 0) {
        snprintf(_err, sizeof(_err), "set_vfo 被拒: status=%u",
                 rep.param_len ? rep.params[0] : 0xFF);
        return false;
    }
    return true;
}

bool RadioDriver::set_frequency(uint32_t freq_hz) {
    return set_vfo(freq_hz, 0, 0, UVK5_DIR_SIMPLEX, false, UVK5_PWR_HIGH);
}

bool RadioDriver::set_modulation(uint8_t mod) {
    if (_fw == UVK5_FW_V3) {
        uint8_t p[1] = { mod };
        uvk5_frame_t rep;
        if (!transact(UVK5_CMD_SET_MOD_V3, p, 1, UVK5_REP_SET_MOD_V3, &rep, 800)) return false;
        return (rep.param_len >= 1 && rep.params[0] == 0);
    }
    snprintf(_err, sizeof(_err), "设置调制仅 V3 固件支持");
    return false;
}

/* ---------------- 状态 ---------------- */

bool RadioDriver::read_rssi(uint16_t *rssi) {
    uvk5_frame_t rep;
    if (!transact(UVK5_CMD_RSSI, nullptr, 0, UVK5_REP_RSSI, &rep, 300)) return false;
    if (rep.param_len < 2) return false;
    if (rssi) *rssi = (uint16_t)(rep.params[0] | (rep.params[1] << 8));
    return true;
}

bool RadioDriver::read_battery_mv(uint16_t *mv) {
    uvk5_frame_t rep;
    if (!transact(UVK5_CMD_ADC, nullptr, 0, UVK5_REP_ADC, &rep, 300)) return false;
    if (rep.param_len < 2) return false;
    if (mv) *mv = (uint16_t)(rep.params[0] | (rep.params[1] << 8));
    return true;
}

bool RadioDriver::read_adc(uint8_t, uint16_t *) {
    snprintf(_err, sizeof(_err), "read_adc 已废弃, 请用 read_rssi/read_battery_mv");
    return false;
}

/* ---------------- EEPROM / 信道 ---------------- */

bool RadioDriver::read_eeprom(uint16_t addr, uint8_t *out, size_t len) {
    if (len == 0 || len > 128 || addr + len > EEPROM_SIZE) return false;
    uint8_t p[8];
    size_t n = uvk5_params_eeprom_read(p, sizeof(p), addr, (uint8_t)len, _session);
    uvk5_frame_t rep;
    // 参考 A (QuanshengDock ChannelStatics.cs): 会话只建立一次, 批量读写前不逐笔
    // 重发 0x0514。B3 固件每收到一次 0x0514 都会: 把 6s PTT 屏蔽倒计时
    // (SerialConfigInProgress) 续满、关背光、并清空 0x0803/0xB5 去重基线
    // (app/uart.c:271-282) —— 这正是"读 VFO 后下一次增量抓屏必成 3077B 最大帧"
    // 和"每笔 EEPROM 都拖 6 秒禁发窗口"的来源。
    // 仅当上一笔失败 (电台复位/失步导致 Timestamp 失配, 固件会静默丢包)
    // 才在重试前补发一次 0x0514 自愈。
    for (uint8_t attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0) {               // 首次尝试复用连接/探测建立的会话
            send_hello_ff();
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        if (!transact(UVK5_CMD_EEPROM_READ, p, n, UVK5_REP_EEPROM_READ, &rep, 800))
            continue;
        // 回复: [offset:u16][size:u8][pad:u8][data...]
        if (rep.param_len < 4) continue;
        uint16_t off = (uint16_t)(rep.params[0] | (rep.params[1] << 8));
        uint8_t sz = rep.params[2];
        if (off != addr || sz < len || rep.param_len < 4 + len) continue;
        memcpy(out, rep.params + 4, len);
        return true;
    }
    snprintf(_err, sizeof(_err), "读 EEPROM 失败 addr=0x%04X len=%u", addr, (unsigned)len);
    return false;
}

// LoseHu 实时读 BK4819 寄存器 (0x0601, 无会话要求)。
// 回复 [reg:u8][value:u16]。REG_38/REG_39 = 当前调谐频率 (10Hz 单位, 低16+高16),
// 可用来实时感知按键改频, 不依赖 EEPROM 是否落盘。
bool RadioDriver::read_bk4819_reg(uint8_t reg, uint16_t *val) {
    if (!_ready) {
        snprintf(_err, sizeof(_err), "串口未就绪");
        return false;
    }
    uint8_t p[1] = { reg };
    uvk5_frame_t rep;
    for (uint8_t attempt = 0; attempt < 2; attempt++) {
        if (!transact(UVK5_CMD_BK_READ_LH, p, sizeof(p),
                      UVK5_CMD_BK_READ_LH, &rep, 400, 1))
            continue;
        if (rep.param_len < 3) continue;
        if (rep.params[0] != reg) continue;
        if (val) *val = (uint16_t)(rep.params[1] | (rep.params[2] << 8));
        return true;
    }
    snprintf(_err, sizeof(_err), "读 BK4819 寄存器失败 reg=0x%02X (固件可能未启用 0x0601)", reg);
    return false;
}

bool RadioDriver::write_eeprom(uint16_t addr, const uint8_t *data, size_t len) {
    if (len == 0 || (len % 8) != 0 || addr + len > EEPROM_SIZE) {
        snprintf(_err, sizeof(_err), "写 EEPROM 长度需 8 的倍数");
        return false;
    }
    uint8_t p[8 + 128];
    size_t n = uvk5_params_eeprom_write(p, sizeof(p), addr, data, len, _session);
    if (!n) return false;
    uvk5_frame_t rep;
    for (uint8_t attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0) {               // 同 read_eeprom: 只在失败重试时补会话
            send_hello_ff();
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        if (transact(UVK5_CMD_EEPROM_WRITE, p, n, UVK5_REP_EEPROM_WRITE, &rep, 1000))
            return true;
    }
    snprintf(_err, sizeof(_err), "写 EEPROM 失败 addr=0x%04X len=%u", addr, (unsigned)len);
    return false;
}

bool RadioDriver::read_channel(uint8_t index, uvk5_channel_t *ch) {
    if (index >= CHANNEL_COUNT) return false;
    uint8_t buf[CHANNEL_SIZE];
    if (!read_eeprom(index * CHANNEL_SIZE, buf, CHANNEL_SIZE)) return false;

    memset(ch, 0, sizeof(*ch));
    ch->index = index;
    uint32_t f = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
                 ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
    uint32_t o = (uint32_t)buf[4] | ((uint32_t)buf[5] << 8) |
                 ((uint32_t)buf[6] << 16) | ((uint32_t)buf[7] << 24);
    // 经典 DOCK (LoseHu/nicsure/egzumer) 的信道频率以 10 Hz 为单位存储
    // (参考 quansheng-dock-fw/settings.c: RADIO_InitInfo(..., 43350000) = 433.50000MHz)
    // 实测: 信道0 原始 43990000 -> 439.900MHz, 偏移 500000 -> 5.000MHz (70cm 中继标准偏移)
    ch->freq_hz = (f & 0x3FFFFFFF) * 10u;
    ch->offset_hz = (int32_t)((o & 0x3FFFFFFF) * 10u);
    // 名称/功率/带宽等其余字段布局待按你的固件 EEPROM 映射补全 (TODO)
    return ch->freq_hz > 0;
}

bool RadioDriver::write_channel(const uvk5_channel_t *) {
    snprintf(_err, sizeof(_err), "write_channel 未实现 (避免写坏信道, 待确认 EEPROM 映射)");
    return false;
}

// 读 VFO 运行时状态 (经典固件, 纯只读, 不改电台)。
// 地址与字节布局逐一对应 LoseHu settings.c 的 SETTINGS_InitEEPROM / radio.c:541。
bool RadioDriver::read_vfo_state(uvk5_vfo_state_t *st) {
    if (_fw != UVK5_FW_CLASSIC || !_ready) {
        snprintf(_err, sizeof(_err), "VFO 状态仅经典 DOCK 固件支持");
        return false;
    }
    memset(st, 0, sizeof(*st));
    uint8_t cfg[8];

    if (!read_eeprom(0x0E78, cfg, 8)) return false;   // 0x0E78..0E7F
    st->cross_band = (cfg[2] < 3) ? cfg[2] : 0;       // [2] CROSS_BAND_RX_TX
    st->dual_watch = (cfg[4] < 3) ? cfg[4] : 0;       // [4] DUAL_WATCH

    if (!read_eeprom(0x0EA8, cfg, 8)) return false;   // 0x0EA8..0EAF
    st->tx_vfo = (cfg[3] < 2) ? cfg[3] : 0;           // [3] TX_VFO

    if (!read_eeprom(0x0E80, cfg, 8)) return false;   // 0x0E80..0E87
    // settings.c:75  ScreenChannel[0]=[0] MrChannel[0]=[1] FreqChannel[0]=[2]
    //                ScreenChannel[1]=[3] MrChannel[1]=[4] FreqChannel[1]=[5]
    // ScreenChannel 才是当前显示源: <=199 信道模式, >=200 频率模式 (misc.h:35-37)
    uint8_t screen_a = cfg[0], screen_b = cfg[3];

    if (!read_eeprom(0x0E70, cfg, 8)) return false;   // 0x0E70..0E77
    st->squelch = (cfg[1] < 10) ? cfg[1] : 1;         // [1] SQUELCH_LEVEL

    // radio.c:541  RX_VFO = (CROSS_BAND_RX_TX==OFF || DUAL_WATCH!=OFF) ? TX_VFO : !TX_VFO
    st->vfo = (st->cross_band == 0 || st->dual_watch != 0) ? st->tx_vfo : (st->tx_vfo ^ 1);

    // 按固件 radio.c:219 精确复刻频率槽地址:
    //   IS_MR_CHANNEL(ch<=199): base = ch*16          (信道模式, 频率来自该信道数据)
    //   IS_FREQ_CHANNEL(ch>=200): base = 0x0C80+(ch-200)*32 + VFO*16
    // 旧代码无条件按频率模式算, 信道模式下 (ch-200) 下溢 -> 读到乱地址
    // -> 出现 freq_b=556600000 这种垃圾值。
    uint8_t vb[8];
    uint16_t addrA = (screen_a <= 199)
                     ? (uint16_t)screen_a * 16u
                     : (uint16_t)(0x0C80u + ((uint16_t)screen_a - 200u) * 32u + 0u);
    uint16_t addrB = (screen_b <= 199)
                     ? (uint16_t)screen_b * 16u
                     : (uint16_t)(0x0C80u + ((uint16_t)screen_b - 200u) * 32u + 16u);
    if (read_eeprom(addrA, vb, 8)) {
        uint32_t f = (uint32_t)vb[0] | ((uint32_t)vb[1] << 8) |
                     ((uint32_t)vb[2] << 16) | ((uint32_t)vb[3] << 24);
        if (f != 0xFFFFFFFFu) st->freq_a_hz = (f & 0x3FFFFFFF) * 10u;  // 10 Hz -> Hz
    }
    if (read_eeprom(addrB, vb, 8)) {
        uint32_t f = (uint32_t)vb[0] | ((uint32_t)vb[1] << 8) |
                     ((uint32_t)vb[2] << 16) | ((uint32_t)vb[3] << 24);
        if (f != 0xFFFFFFFFu) st->freq_b_hz = (f & 0x3FFFFFFF) * 10u;
    }
    st->valid = (st->freq_a_hz > 0 || st->freq_b_hz > 0);
    return st->valid;
}

/* ---------------- 协议不支持的控制 ---------------- */

bool RadioDriver::set_squelch(uint8_t) {
    snprintf(_err, sizeof(_err), "DOCK 无独立静噪命令; 可用寄存器或电台本地设置");
    return false;
}

bool RadioDriver::set_volume(uint8_t) {
    snprintf(_err, sizeof(_err), "DOCK 无独立音量命令; 可用按键模拟或电台本地设置");
    return false;
}

bool RadioDriver::set_filter(bool) {
    snprintf(_err, sizeof(_err), "DOCK 无独立带宽命令; 可用 V3 0x0873 的 narrow 字段");
    return false;
}

const char *RadioDriver::last_error() { return _err; }
