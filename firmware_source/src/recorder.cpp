#include "recorder.h"
#include "audio_io.h"
#include "esp_heap_caps.h"
#include <SD.h>
#include <LittleFS.h>
#include <ESPAsyncWebServer.h>
#include <time.h>

#ifndef SD_CS
#define SD_CS 13
#define SD_SCK 18
#define SD_MOSI 23
#define SD_MISO 19
#endif

Recorder recorder;
const char *Recorder::STORAGE_DIR = "/rec";

#define AUTO_START_FRAMES 3      // 持续有声 60ms 开始
#define AUTO_STOP_FRAMES 25      // 持续无声 500ms 停止

// 全链 48kHz: 20ms 帧 = 960 样本 * 2B = 1920B (与 AUDIO_FRAME_BYTES 一致,
// 绝不能按旧 8kHz 的 320B 截断, 否则每帧只录前 3.33ms, 回放严重失真)
#define REC_FRAME_BYTES AUDIO_FRAME_BYTES
#define REC_Q_FRAMES 96          // 约 1.9 秒缓冲
#define REC_MIN_FREE (256UL * 1024)   // 剩余空间低于 256KB 时拒绝/停止录音

struct rec_frame_t {
    uint16_t len;
    uint8_t data[REC_FRAME_BYTES];
};

static bool fs_mkdir(fs::FS &fs, const char *dir) {
    if (fs.exists(dir)) return true;
    return fs.mkdir(dir);
}

static double rms_of(const int16_t *pcm, size_t n) {
    if (!n) return 0;
    double sum = 0;
    for (size_t i = 0; i < n; i++) sum += (double)pcm[i] * pcm[i];
    return sqrt(sum / n);
}

bool Recorder::init() {
    // 只写外挂 SD, 板载 flash 不再承担录音 (规避 littlefs 分配器长会话假满/除零崩溃).
    // 无 SD 时录音整体禁用, 仅网络实时音频流.
#ifdef UVK5_S3
    // S3 开发板当前未装 SD 卡: 直接禁用录音, 避免占用与 ES8389 冲突的 SPI/引脚
    _fs = nullptr;
    Serial.println("[rec] S3: 未装 SD 卡, 录音已禁用 (仅网络实时音频流)");
#else
    SPIClass spi(VSPI);
    spi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
    if (SD.begin(SD_CS, spi)) {
        _fs = &SD;
        Serial.println("[rec] SD 卡就绪");
    } else {
        _fs = nullptr;
        Serial.println("[rec] 未检测到 SD 卡: 录音已禁用, 仅网络实时音频流");
    }
    if (_fs) {
        fs_mkdir(*_fs, STORAGE_DIR);
        Serial.printf("[rec] 存储: 总 %u MB, 已用 %u KB\n",
                      (unsigned)(SD.totalBytes() / 1048576),
                      (unsigned)(SD.usedBytes() / 1024));
    }
#endif

    // 48kHz 后单帧 1920B, 96 槽 ≈ 180KB, 远超内部 RAM 空闲量:
    // 优先在 PSRAM 分配, 失败才退回内部 RAM 小深度队列; 绝不允许 _q==NULL 仍启动任务。
    if (!_q) {
#ifdef UVK5_S3
        _q = xQueueCreateWithCaps(REC_Q_FRAMES, sizeof(rec_frame_t), MALLOC_CAP_SPIRAM);
        if (!_q) {
            Serial.println("[rec] PSRAM 队列分配失败, 退回内部 RAM 16 槽");
            _q = xQueueCreate(16, sizeof(rec_frame_t));
        }
#else
        _q = xQueueCreate(REC_Q_FRAMES, sizeof(rec_frame_t));
#endif
    }
    if (!_q) {
        Serial.println("[rec] 队列创建失败, 录音禁用");
        return false;
    }
    if (!_mtx) _mtx = xSemaphoreCreateRecursiveMutex();   // 递归锁, 会话级串行化所有 FS 访问
    // 无存储 (如 S3 未装 SD) 时完全不启动录音任务, 省一个 8192B 栈任务
    if (_fs && !_task) {
        xTaskCreatePinnedToCore(task_entry, "recstore", 8192, this, 3, &_task, 1);
    }
    return true;
}

// ---------------- 音频回调侧 (轻量, 只做 RMS + 入队) ----------------

void Recorder::feed(const int16_t *pcm, size_t n) {
    if (_paused || !_q || !_fs) return;   // 无存储: 不录音 (仅网络实时音频流)

    if (_auto && !_recording) {
        if (rms_of(pcm, n) > _thresh) {
            if (++_speech_frames >= AUTO_START_FRAMES) start();
        } else {
            _speech_frames = 0;
        }
    }

    if (!_recording) return;

    if (_auto) {
        if (rms_of(pcm, n) > _thresh) {
            _silence_frames = 0;
        } else if (++_silence_frames >= AUTO_STOP_FRAMES) {
            stop();
            return;
        }
    }

    rec_frame_t f;
    size_t bytes = n * sizeof(int16_t);
    if (bytes > REC_FRAME_BYTES) bytes = REC_FRAME_BYTES;
    f.len = (uint16_t)bytes;
    memcpy(f.data, pcm, bytes);
    xQueueSend(_q, &f, 0);   // 队列满则丢弃该帧, 绝不阻塞音频
}

// ---------------- 存储任务 ----------------

void Recorder::task_entry(void *arg) { static_cast<Recorder *>(arg)->task(); }

void Recorder::task() {
    rec_frame_t f;
    while (true) {
        if (!_q) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
        if (_paused) {
            while (xQueueReceive(_q, &f, 0) == pdTRUE) {}
            if (_open) {
                close_file();                 // 调用者已持锁
                xSemaphoreGiveRecursive(_mtx);
                _open = false;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (xQueueReceive(_q, &f, pdMS_TO_TICKS(150)) == pdTRUE) {
            if (!_recording) continue;
            if (!_open) {
                // 开始录音会话: 全程持递归锁, 与 web 侧操作完全串行
                if (xSemaphoreTakeRecursive(_mtx, pdMS_TO_TICKS(2000)) != pdTRUE) continue;
                if (!open_file()) {
                    // 无存储/空间不足: 停止本次录音并退出自动模式, 避免每帧重试风暴
                    _recording = false;
                    _auto = false;
                    xSemaphoreGiveRecursive(_mtx);
                    continue;
                }
            }
            size_t w = _file.write(f.data, f.len);
            if (w != f.len) {
                Serial.printf("[rec] 写盘异常: 期望%u 实写%u, 已用 %u KB\n",
                              (unsigned)f.len, (unsigned)w,
                              (unsigned)(SD.usedBytes() / 1024));
                _recording = false;   // 写入失败视为异常, 干净收尾 (空闲分支会 close)
            }
            _data_len += w;

            // 周期性 flush(): 提交数据, 降低断电丢数据量
            if (++_frames_since_sync >= 50) {   // 50 帧 ≈ 1 秒
                _frames_since_sync = 0;
                _file.flush();
                if (!_file) {
                    Serial.println("[rec] 文件已失效(同步失败), 停止录音");
                    _recording = false;
                } else if (!space_ok()) {
                    Serial.println("[rec] 存储空间不足, 停止录音");
                    _recording = false;
                }
            }
            if (!_recording && _open) {
                close_file();
                xSemaphoreGiveRecursive(_mtx);
            }
        } else {
            // 空闲: 已停止则收尾关闭并释放锁
            if (_open && !_recording) {
                close_file();
                xSemaphoreGiveRecursive(_mtx);
            }
        }
    }
}

bool Recorder::open_file() {
    if (!_fs) return false;
    if (!space_ok()) {
        if (!_no_space) {
            Serial.println("[rec] 空间不足, 拒绝开始录音");
            _no_space = true;
        }
        return false;
    }
    _no_space = false;

    char name[64];
    time_t now = time(nullptr);
    struct tm ti;
    if (now > 1600000000 && localtime_r(&now, &ti)) {
        snprintf(name, sizeof(name), "%s/%04d%02d%02d_%02d%02d%02d.wav",
                 STORAGE_DIR, ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday,
                 ti.tm_hour, ti.tm_min, ti.tm_sec);
    } else {
        snprintf(name, sizeof(name), "%s/rec_%lu.wav", STORAGE_DIR,
                 (unsigned long)(millis() / 1000));
    }

    // 避免重名
    if (_fs->exists(name)) {
        char alt[80];
        for (int k = 1; k < 1000; k++) {
            snprintf(alt, sizeof(alt), "%s.%03d", name, k);
            // 把 ".NNN" 放到 ".wav" 之前
            String base = String(name);
            base.replace(".wav", "");
            snprintf(alt, sizeof(alt), "%s_%03d.wav", base.c_str(), k);
            if (!_fs->exists(alt)) { strncpy(name, alt, sizeof(name)); break; }
        }
    }

    _file = _fs->open(name, FILE_WRITE);
    if (!_file) {
        Serial.printf("[rec] 打开失败: %s\n", name);
        return false;
    }
    _data_len = 0;
    _frames_since_sync = 0;
    write_header(0);
    _open = true;
    Serial.printf("[rec] 开始录音: %s\n", name);
    Serial.printf("[rec]   存储占用: %u KB / %u KB\n",
                  (unsigned)(SD.usedBytes() / 1024),
                  (unsigned)(SD.totalBytes() / 1024));
    return true;
}

void Recorder::close_file() {
    // 调用者必须已持有 _mtx
    if (!_open) return;
    update_header();
    _file.close();
    _open = false;
    Serial.printf("[rec] 录音结束, %u 字节\n", (unsigned)_data_len);
    _data_len = 0;
}

bool Recorder::start() {
    if (!_fs || _paused) return false;
    if (!space_ok()) {
        if (!_no_space) {
            Serial.println("[rec] 空间不足, 拒绝开始录音");
            _no_space = true;
        }
        return false;
    }
    _no_space = false;
    if (!_recording) {
        _speech_frames = 0;
        _silence_frames = 0;
        _recording = true;
    }
    return true;
}

void Recorder::stop() { _recording = false; }

bool Recorder::is_recording() { return _recording && !_paused && _fs; }

void Recorder::set_auto(bool on, uint16_t thresh) {
    if (on && !_fs) {            // 无存储时不接受自动录音
        _auto = false;
        return;
    }
    _auto = on;
    if (thresh) _thresh = thresh;
    if (!on && _recording) stop();
}

bool Recorder::is_auto() { return _auto; }

void Recorder::pause(bool p) {
    _paused = p;
    if (p) _recording = false;   // 暂停时停止录音, 由任务关闭文件
}

bool Recorder::is_paused() { return _paused; }

bool Recorder::available() { return _fs != nullptr; }

bool Recorder::space_ok() {
    if (!_fs) return false;
    size_t total = SD.totalBytes();
    size_t used = SD.usedBytes();
    if (total == 0) return false;
    return (total - used) > REC_MIN_FREE;   // 至少保留 256KB 余量
}

size_t Recorder::current_size() { return _data_len; }

fs::FS &Recorder::fs() {
    static LittleFSFS little_default;
    if (_fs) return *_fs;
    return little_default;
}

String Recorder::list_files() {
    String json = "[";
    bool first = true;
    if (_fs && _mtx && xSemaphoreTakeRecursive(_mtx, pdMS_TO_TICKS(1000)) == pdTRUE) {
        File dir = _fs->open(STORAGE_DIR, "r");
        if (dir) {
            File f = dir.openNextFile();
            while (f) {
                if (!f.isDirectory()) {
                    if (!first) json += ",";
                    json += "\"" + String(f.name()) + "\"";
                    first = false;
                }
                f.close();
                f = dir.openNextFile();
            }
            dir.close();
        }
        xSemaphoreGiveRecursive(_mtx);
    }
    json += "]";
    return json;
}

bool Recorder::fs_exists(const char *path) {
    bool r = false;
    if (_fs && _mtx && xSemaphoreTakeRecursive(_mtx, pdMS_TO_TICKS(3000)) == pdTRUE) {
        r = _fs->exists(path);
        xSemaphoreGiveRecursive(_mtx);
    }
    return r;
}

void Recorder::stream_file(AsyncWebServerRequest *req, const char *path) {
    if (!_fs || !_mtx || xSemaphoreTakeRecursive(_mtx, pdMS_TO_TICKS(3000)) != pdTRUE) {
        req->send(503, "text/plain", "busy");
        return;
    }
    File f = _fs->open(path, "r");
    if (!f) {
        xSemaphoreGiveRecursive(_mtx);
        req->send(404, "text/plain", "Not Found");
        return;
    }
    if (f.size() > 256 * 1024) {
        f.close();
        xSemaphoreGiveRecursive(_mtx);
        req->send(413, "text/plain", "too large");
        return;
    }
    AsyncResponseStream *resp = req->beginResponseStream("audio/wav");
    uint8_t buf[1024];
    size_t rd;
    while ((rd = f.read(buf, sizeof(buf))) > 0) {
        resp->write(buf, rd);
    }
    f.close();
    xSemaphoreGiveRecursive(_mtx);
    req->send(resp);
}

void Recorder::write_header(uint32_t data_len) {
    if (!_file) return;
    uint8_t h[44];
    uint32_t riff = 36 + data_len;
    uint16_t fmt = 1;
    uint16_t ch = 1;
    // 与 feed() 写入的 PCM 采样率严格一致 (48kHz 全链零重采样)
    uint32_t rate = AUDIO_SAMPLE_RATE;
    uint32_t brate = AUDIO_SAMPLE_RATE * 2;
    uint16_t align = 2;
    uint16_t bits = 16;

    memcpy(h, "RIFF", 4);
    memcpy(h + 4, &riff, 4);
    memcpy(h + 8, "WAVE", 4);
    memcpy(h + 12, "fmt ", 4);
    uint32_t fsz = 16;
    memcpy(h + 16, &fsz, 4);
    memcpy(h + 20, &fmt, 2);
    memcpy(h + 22, &ch, 2);
    memcpy(h + 24, &rate, 4);
    memcpy(h + 28, &brate, 4);
    memcpy(h + 32, &align, 2);
    memcpy(h + 36, &bits, 2);
    memcpy(h + 38, "data", 4);
    memcpy(h + 40, &data_len, 4);

    _file.seek(0);
    _file.write(h, 44);
    _file.seek(44);
}

void Recorder::update_header() {
    if (!_file) return;
    _file.flush();
    uint32_t riff = 36 + _data_len;
    _file.seek(4);
    _file.write((const uint8_t *)&riff, 4);
    _file.seek(40);
    _file.write((const uint8_t *)&_data_len, 4);
    _file.flush();
    // 不追加 seek: 文件即将关闭, 结尾定位无意义且多余
}
