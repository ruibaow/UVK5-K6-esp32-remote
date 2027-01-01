/* ===========================================================================
 * [v1.133] 任务栈 PSRAM 分配统一入口
 *
 * 背景: ESP32-S3 N16R8 内部可用动态 RAM 仅 271KiB, 开机常驻后只剩 ~19KB。
 * 原项目 14 个任务栈共 ~76KB 全部从内部 RAM 分配, 导致:
 *   - mbedTLS/esp-aes 硬件 AES 瞬时申请失败 ("esp-aes: Failed to allocate memory")
 *   - lwIP 发送缓冲 EAGAIN 风暴、HTTPS 大页面传输截断/超时 (WebUI 打不开)
 *   - sqpoll 栈溢出 -> RTC_SW_CPU_RST 重启
 *   - OTA 写 Flash 时 16KB 内部 RAM 中转块申请风险
 *
 * 已验证前提 (webrtc_bridge.c v1.100 注释与实测):
 *   - CONFIG_SPIRAM_XIP_FROM_PSRAM=y 把 .text/.rodata 重映射到 PSRAM,
 *     OTA 擦写 Flash 期间不禁用 cache, PSRAM 栈在 OTA 窗口同样安全;
 *   - CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM=y 允许外部内存作任务栈;
 *   - xTaskCreatePinnedToCoreWithCaps(..., MALLOC_CAP_SPIRAM) 已在
 *     webrtc_enc (40KB) 上实测通过, 仅 TCB 仍占内部 RAM (~400B/任务)。
 *
 * 仅把任务栈搬走, 不改变任务优先级/核心绑定/栈深度语义。
 * =========================================================================== */
#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"

static inline BaseType_t xTaskCreatePinnedPSRAM(
    TaskFunction_t pxTaskCode, const char *pcName, uint32_t usStackDepth,
    void *pvParameters, UBaseType_t uxPriority, TaskHandle_t *pxCreatedTask,
    BaseType_t xCoreID)
{
    return xTaskCreatePinnedToCoreWithCaps(pxTaskCode, pcName, usStackDepth,
                                           pvParameters, uxPriority,
                                           pxCreatedTask, xCoreID,
                                           MALLOC_CAP_SPIRAM);
}

static inline BaseType_t xTaskCreatePSRAM(
    TaskFunction_t pxTaskCode, const char *pcName, uint32_t usStackDepth,
    void *pvParameters, UBaseType_t uxPriority, TaskHandle_t *pxCreatedTask)
{
    return xTaskCreatePinnedToCoreWithCaps(pxTaskCode, pcName, usStackDepth,
                                           pvParameters, uxPriority,
                                           pxCreatedTask, tskNO_AFFINITY,
                                           MALLOC_CAP_SPIRAM);
}
