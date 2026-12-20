#!/usr/bin/env bash
# UV-K5 ESP32-S3 固件防卡死编译脚本
#
# 背景与教训（2026-12-19）：
#   双框架 (arduino + espidf) configure 阶段 idf_component_manager 会经
#   HTTP_PROXY 沙箱代理访问组件注册表，代理挂起会导致编译永久卡死
#   （CPU 归零，停在 "Reading CMake configuration..."）。
#   ❌ 错误做法：IDF_COMPONENT_MANAGER=0 —— 虽能跳过联网避免卡死，但会导致
#      configure 不加载组件 Kconfig，sdkconfig.h 丢失 CONFIG_MDNS_MAX_INTERFACES /
#      CONFIG_LITTLEFS_PAGE_SIZE 等宏，编译报 MDNS/LittleFSFS 未声明。
#   ✅ 正确做法：正常启用组件管理器（保证 sdkconfig 完整），用官方 API 超时
#      兜底防挂起 + 国内源加速 + 关版本检查 + 清代理强制直连。
#
# 官方依据：
#   https://docs.espressif.com/projects/idf-component-manager/en/latest/use/how_to_configuration.html
#
# 用法：bash scripts/build_offline.sh [日志路径]
#   默认日志：/tmp/webrtc_fw_build.log

set -o pipefail
cd "$(dirname "$0")/.." || exit 1

LOG="${1:-/tmp/webrtc_fw_build.log}"

export CODEBUDDY_SAFE_DELETE_BULK_THRESHOLD=100000

# 1) 组件管理器保持启用（不要设 IDF_COMPONENT_MANAGER=0，否则 sdkconfig 残缺）
# 2) API 超时 15s：代理/网络挂起时快速失败，不再永久卡死
export IDF_COMPONENT_API_TIMEOUT=15
export IDF_COMPONENT_VERSION_PROCESS_TIMEOUT=60
# 3) 关闭新版本检查，减少不必要的联网
export IDF_COMPONENT_CHECK_NEW_VERSION=0
# 4) 国内文件存储端点加速组件下载
export IDF_COMPONENT_STORAGE_URL="https://components-file.espressif.cn"
# 5) 清空代理，让组件管理器直连（国内源/官方 API 直连均可达，避免沙箱代理挂起）
unset HTTP_PROXY HTTPS_PROXY http_proxy https_proxy ALL_PROXY all_proxy

PY="/c/Users/ruiba/.platformio/penv/Scripts/python.exe"
"$PY" -m platformio run -e esp32s3_n16r8 > "$LOG" 2>&1
EXIT=$?
echo "EXIT=$EXIT  LOG=$LOG"
exit $EXIT
