#pragma once
#include <Arduino.h>
#include <FS.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>

class AsyncWebServerRequest;

// 录音: 自动触发, 写入 WAV (PCM16 48kHz, 与全链音频一致), 仅写外挂 SD 卡.
// 没有 SD 卡时录音完全禁用 (板载 flash 不承担录音, 规避 littlefs 2.9.0 分配器
// 长会话假满/除零崩溃), 此时仅保留网络实时音频流.
// 音频回调 feed() 只把 PCM 塞进队列; 真正的文件/Flash I/O 由独立低优先级任务完成,
// 避免在音频任务里做阻塞式存储操作 (会导致音频卡顿, 且在 OTA 并发擦写时崩溃).
//
// 并发安全: 所有存储访问 (录音写入, 列表, exists, 下载) 都经由同一个递归互斥锁
// _mtx 串行化. 录音任务在"开文件→写入→关闭"整个会话期间持有该锁,
// web 侧操作带超时短暂取锁, 冲突时放弃.
class Recorder {
public:
    // 挂载存储: 仅 SD. 无 SD 时返回 true 但录音不可用 (available()==false)
    bool init();

    // 是否有可用存储 (SD 卡). 无存储时录音全部禁用, 仅实时音频流
    bool available();

    // 每帧调用 (来自音频 RX 回调) —— 绝不做阻塞 I/O
    void feed(const int16_t *pcm, size_t n);

    // 手动开关
    bool start();
    void stop();
    bool is_recording();

    // 自动触发开关与阈值
    void set_auto(bool on, uint16_t rms_thresh = 1500);
    bool is_auto();

    // 暂停/恢复所有存储 I/O (OTA 升级期间调用)
    void pause(bool p);
    bool is_paused();

    // 已录文件列表 (JSON 数组字符串, 线程安全)
    String list_files();

    // 线程安全的 exists (web 下载检查用)
    bool fs_exists(const char *path);

    // 线程安全的 WAV 下载: 取锁读出文件并流式发给客户端
    void stream_file(AsyncWebServerRequest *req, const char *path);

    // 当前录音文件长度 (字节), 未录音返回 0
    size_t current_size();

    fs::FS &fs();

    static const char *STORAGE_DIR;   // "/rec"

private:
    static void task_entry(void *arg);
    void task();

    // 以下三个只能由存储任务持有 _mtx 时调用
    bool open_file();
    void close_file();
    void write_header(uint32_t data_len);
    void update_header();

    fs::FS *_fs = nullptr;
    bool _auto = true;
    volatile bool _recording = false;
    volatile bool _paused = false;
    uint16_t _thresh = 1500;
    bool _no_space = false;   // 空间不足锁存, 防止重复打印/重试风暴

    File _file;
    bool _open = false;
    volatile size_t _data_len = 0;

    QueueHandle_t _q = nullptr;
    SemaphoreHandle_t _mtx = nullptr;
    TaskHandle_t _task = nullptr;

    // 触发状态机
    uint32_t _speech_frames = 0;
    uint32_t _silence_frames = 0;

    // 距上次文件同步经过的帧数: 周期性 flush()(=fflush+fsync) 提交数据,
    // 降低断电丢数据量 (SD 无 littlefs 分配器问题, 保留同步仅出于可靠性)
    uint32_t _frames_since_sync = 0;

    // 剩余空间是否足够 (SD: 小于 REC_MIN_FREE 视为不足)
    bool space_ok();
};

extern Recorder recorder;
