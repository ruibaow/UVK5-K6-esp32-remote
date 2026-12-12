#include "radio_driver.h"

#ifndef RADIO_UART_RX
#define RADIO_UART_RX 4
#endif
#ifndef RADIO_UART_TX
#define RADIO_UART_TX 5
#endif

// 按键定速 (针对电台固件 KEYBOARD_Poll/CheckKeys 的消费节奏, 见 key_task 注释):
//   电台 app.c CheckKeys 每 10ms 调 KEYBOARD_Poll; "按下"与"松开"各需约 4 次
//   连续同值采样才注册 (key_debounce_10ms≈4 → 40ms); 固件 gSimulateKey 单帧
//   强制返回 6 次 (60ms) 后才回落到 gSimulateHold。因此:
//   - 按下帧后至少保持 KEY_HOLD_MS 再发释放帧 (保证按下注册);
//   - 相邻两次按下帧间隔 >= KEY_MIN_GAP_MS (保证中间有 >=40ms 的"松开"窗口,
//     否则快速连按会被固件并成一次长按, 中间的按键全部丢失)。
#define KEY_HOLD_MS     70
#define KEY_MIN_GAP_MS  120
#define KEY_RELEASE_GAP_MS 50    // 释放帧后至少 50ms 才允许下一按下 (给固件采到 INVALID)
#define KEY_STUCK_MS    10000   // 按住超时自动释放 (浏览器丢 STOP 的兜底)

RadioDriver radio;

RadioDriver::RadioDriver()
    : _serial(nullptr), _baud(38400), _ready(false),
      _session(UVK5_SESSION_ID), _fw(UVK5_FW_NONE), _ptt_on(false),
      _rx_queue(nullptr), _wlock(nullptr), _tlock(nullptr), _key_q(nullptr),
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
    if (!_tlock) _tlock = xSemaphoreCreateMutex();
    if (!_key_q) _key_q = xQueueCreate(32, sizeof(uint8_t));
    else xQueueReset(_key_q);
    if (!_screen_sem) {
        _screen_sem = xSemaphoreCreateBinary();
    } else {
        xSemaphoreTake(_screen_sem, 0);   // 清残留信号
    }
    // 资源必须齐全才置 _ready —— 曾因堆不足 xQueueCreate 返回 NULL 而不检查,
    // 首次 CAT 轮询 drain() 即 xQueueReceive(NULL) 断言 -> 重启循环
    if (!_rx_queue || !_wlock || !_tlock || !_key_q || !_screen_sem) {
        Serial.println("[radio] 资源创建失败(堆不足), 未就绪");
        return false;
    }
    _ready = true;
    _fw = UVK5_FW_NONE;

    if (!_rx_task) {
        xTaskCreatePinnedToCore(rx_task_entry, "uvk5_rx", 4096, this, 3, &_rx_task, 0);
    }
    if (!_ptt_task) {
        xTaskCreatePinnedToCore(ptt_task_entry, "uvk5_ptt", 4096, this, 2, &_ptt_task, 0);
    }
    if (!_key_task) {
        xTaskCreatePinnedToCore(key_task_entry, "uvk5_key", 3072, this, 4, &_key_task, 0);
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

void RadioDriver::rx_task_entry(void *arg) {
    static_cast<RadioDriver *>(arg)->rx_task();
}

void RadioDriver::rx_task() {
    while (_ready) {
        if (_serial && _serial->available()) {
            uint8_t byte = (uint8_t)_serial->read();
            uvk5_frame_t frame;
            if (uvk5_parser_feed(&_parser, byte, &frame)) {
                if (frame.opcode == UVK5_CMD_SCREEN) {
                    // 0x0803 屏幕帧: 载荷可能远超队列帧上限, 在此即时解码,
                    // 不入队 (ext 指针仅在下一次 feed 前有效)
                    const uint8_t *d = frame.ext ? frame.ext : frame.params;
                    size_t n = frame.ext ? frame.ext_len : frame.param_len;
                    handle_screen_frame(d, n);
                } else {
                    if (_rx_queue) xQueueSend(_rx_queue, &frame, 0);
                }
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
        if (_ptt_on && _fw == UVK5_FW_CLASSIC) {
            send_key(UVK5_KEY_PTT);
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

bool RadioDriver::send(uint16_t opcode, const uint8_t *params, size_t len) {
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
    xSemaphoreTake(_wlock, portMAX_DELAY);
    _serial->write(frame, n);
    _serial->flush();
    xSemaphoreGive(_wlock);
    return true;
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
        xSemaphoreTake(_wlock, portMAX_DELAY);
        drain();
        _serial->write(frame, n);
        _serial->flush();
        xSemaphoreGive(_wlock);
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
    return transact(UVK5_CMD_HELLO, p, n, UVK5_REP_HELLO, &rep, 800);
}

// 会话保活: 发一次 0x0514 但不等回包 (参考 QuanshengDock 的 SendHello —— 它也是
// 发完即走, 随后立刻发 EEPROM 命令)。经典固件 CMD_0514 会把 _session 写入电台侧
// Timestamp; CMD_051B/051D 校验 Timestamp 不符则静默丢弃。电台复位/失步后靠此自愈。
void RadioDriver::send_hello_ff() {
    uint8_t p[4];
    size_t n = uvk5_params_hello(p, sizeof(p), _session);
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
    // 方案 A: 经典 DOCK（nicsure/egzumer/losehu）用串口 CAT 按键模拟 PTT
    // 不接物理 PTT 线。放宽判断，避免探测时序导致 PTT 路径被跳过
    if (_fw == UVK5_FW_CLASSIC) {
        _ptt_on = tx;
        if (tx) {
            send_key(UVK5_KEY_PTT);
        } else {
            send_key(UVK5_KEY_INVALID);
        }
        Serial.printf("[ptt] %s (CAT key %u)\n", tx ? "TX" : "RX",
                      (unsigned)(tx ? UVK5_KEY_PTT : UVK5_KEY_INVALID));
        return true;
    }

    // 鲁棒：已识别固件（非 NONE）且串口就绪，优先走 CAT 按键（LoseHu 常归类为经典系）
    if (_fw != UVK5_FW_NONE && _ready) {
        _ptt_on = tx;
        if (tx) {
            send_key(UVK5_KEY_PTT);
        } else {
            send_key(UVK5_KEY_INVALID);
        }
        Serial.printf("[ptt] %s (CAT key %u, fw=%d)\n", tx ? "TX" : "RX",
                      (unsigned)(tx ? UVK5_KEY_PTT : UVK5_KEY_INVALID), (int)_fw);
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
    return true;
}

bool RadioDriver::send_key(uint8_t key) {
    if (_fw == UVK5_FW_NONE || !_ready) {
        snprintf(_err, sizeof(_err), "未识别到 DOCK 固件或串口未就绪");
        return false;
    }
    // 经典 DOCK 家族（nicsure/egzumer/losehu）均使用 0x0801 CAT 按键格式
    uint8_t p[6];
    size_t n = uvk5_params_key(p, sizeof(p), key, _session);
    return send(UVK5_CMD_KEY, p, n);
}

bool RadioDriver::post_key(uint8_t key) {
    if (!_key_q || !_ready) return false;
    uint8_t k = key;
    if (xQueueSend(_key_q, &k, 0) != pdTRUE) {
        // 队列满 (远超人类连按速度才可能发生): 丢最旧保最新, 绝不阻塞 WS
        uint8_t drop;
        xQueueReceive(_key_q, &drop, 0);
        xQueueSend(_key_q, &k, 0);
    }
    return true;
}

// 按键串行发送任务。
// 电台固件侧的消费节奏 (losehu 0.13.2 源码实证):
//   app.c CheckKeys 每 10ms 调 KEYBOARD_Poll; 按下/松开各需约 4 次同值采样
//   才注册 (key_debounce_10ms), 换值立即重置消抖;
//   keyboard.c gSimulateKey 单帧强制返回 6 次 (60ms) 后才回落 gSimulateHold。
// 若两次"按下"之间固件始终没采到 INVALID (快速连按的 press/release 帧挤在一起,
// 或 WS 突发把帧压成一串), 固件把它们并成一次长按 —— 中间的按键全部丢失。
// 因此统一定速并排队: 按下 -> 保持 KEY_HOLD_MS -> 释放 -> 间隔够了才发下一按下。
// PTT (set_ptt/ptt_task) 直发 send_key, 不经过这里 (要求零延迟)。
void RadioDriver::key_task_entry(void *arg) {
    static_cast<RadioDriver *>(arg)->key_task();
}

void RadioDriver::key_task() {
    uint32_t last_press = 0;    // 最近一次按下帧的发送时刻
    uint32_t press_gate = 0;    // 下一按下帧允许发送的最早时刻
    bool held = false;          // 已发按下帧、尚未发释放帧

    auto do_release = [&]() {
        uint32_t h = millis() - last_press;
        if (h < KEY_HOLD_MS) vTaskDelay(pdMS_TO_TICKS(KEY_HOLD_MS - h));
        send_key(UVK5_KEY_INVALID);
        held = false;
        // 下一按下: 既要距本按下帧 >= KEY_MIN_GAP_MS, 也要距释放帧 >= KEY_RELEASE_GAP_MS
        // (释放帧发出后固件还需连续采到几次 INVALID 才算松开)
        uint32_t g1 = last_press + KEY_MIN_GAP_MS;
        uint32_t g2 = millis() + KEY_RELEASE_GAP_MS;
        press_gate = (g1 > g2) ? g1 : g2;
    };

    while (_ready) {
        uint8_t k;
        if (xQueueReceive(_key_q, &k, pdMS_TO_TICKS(20)) != pdTRUE) {
            // 兜底: 按住超时自动释放 (浏览器异常丢失 STOP 时防卡键)
            if (held && millis() - last_press >= KEY_STUCK_MS) do_release();
            continue;
        }
        if (k == UVK5_KEY_INVALID) {
            if (!held) continue;            // 冗余 STOP: 跳过
            do_release();
        } else {
            if (held) do_release();         // 上一按键未等到 STOP: 先补释放
            uint32_t now = millis();
            if (now < press_gate) vTaskDelay(pdMS_TO_TICKS(press_gate - now));
            if (!send_key(k)) continue;     // 固件未识别/未连接: 不进入按下态
            last_press = millis();
            held = true;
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
    uint8_t p = diff ? 1 : 0;
    bool ok = send(UVK5_CMD_SCREEN, &p, 1);
    // 屏幕帧由 rx_task 解码后给信号; 典型 <200ms, 超时放宽到 2s
    if (ok && _screen_sem &&
        xSemaphoreTake(_screen_sem, pdMS_TO_TICKS(2000)) != pdTRUE) {
        snprintf(_err, sizeof(_err), "屏幕转储超时");
        ok = false;
    }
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
        snprintf(_err, sizeof(_err), "串口设频需 V3 固件 (0x0873); 经典固件请用硬件/按键");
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
    // 每次尝试前先保活会话 (参考 QuanshengDock: 每个 EEPROM 操作前都 SendHello),
    // 否则电台侧 Timestamp 一旦失配, 后续读全部静默失败 (即"第一次成后面全败")。
    for (uint8_t attempt = 0; attempt < 3; attempt++) {
        send_hello_ff();
        vTaskDelay(pdMS_TO_TICKS(5));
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
        send_hello_ff();
        vTaskDelay(pdMS_TO_TICKS(5));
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
