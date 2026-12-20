"""按乐鑫官方 esp-webrtc-solution sdkconfig.defaults 对齐内存分配配置。
官方 doorbell_local / doorbell_demo 均使用:
    CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=256
    CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y
    CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y
本脚本同时修改源文件与 PlatformIO/IDF 构建缓存(config/ 下三份), 避免缓存不覆盖。
"""
import io, json, os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD_CFG = os.path.join(ROOT, ".pio", "build", "esp32s3_n16r8", "config")


def rw(path, fn):
    with io.open(path, "r", encoding="utf-8") as f:
        s = f.read()
    ns = fn(s)
    with io.open(path, "w", encoding="utf-8", newline="") as f:
        f.write(ns)
    print("modified:", os.path.relpath(path, ROOT))


# ---- 1) sdkconfig.defaults (源) ----
def defaults(s):
    s = s.replace("CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=512",
                  "CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=256")
    if "CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP" not in s:
        s += ("\n# 官方 esp-webrtc-solution: 把 mbedTLS/LWIP 大块分配到 PSRAM,\n"
              "# 给 esp_peer DTLS + 手写 HTTPS 握手留出 internal RAM\n"
              "CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y\n"
              "CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y\n")
    else:
        s = s.replace("# CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP is not set",
                      "CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y")
        if "CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y" not in s:
            s += "CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y\n"
    return s


# ---- 2) sdkconfig.esp32s3_n16r8 (源) ----
def envcfg(s):
    s = s.replace("CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=512",
                  "CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=256")
    s = s.replace("# CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP is not set",
                  "CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y")
    s = s.replace("CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC=y",
                  "# CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC is not set")
    s = s.replace("# CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC is not set",
                  "CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y")
    return s


# ---- 3) build sdkconfig.h (真正被 C 源码 include) ----
def hdr(s):
    s = s.replace("#define CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL 512",
                  "#define CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL 256")
    s = s.replace("#define CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC 1\n", "")
    if "#define CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC" not in s:
        s = s.replace("#define CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN 1\n",
                      "#define CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC 1\n"
                      "#define CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN 1\n")
    if "#define CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP" not in s:
        s = s.replace("#define CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL 32768\n",
                      "#define CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL 32768\n"
                      "#define CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP 1\n")
    return s


# ---- 4) build sdkconfig.cmake ----
def cmake(s):
    s = s.replace('set(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL "512")',
                  'set(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL "256")')
    s = s.replace('set(CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP "")',
                  'set(CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP "y")')
    s = s.replace('set(CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC "y")',
                  'set(CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC "")')
    s = s.replace('set(CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC "")',
                  'set(CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC "y")')
    return s


# ---- 5) build sdkconfig.json ----
def jsonfn(s):
    d = json.loads(s)
    d["SPIRAM_MALLOC_ALWAYSINTERNAL"] = 256
    d["SPIRAM_TRY_ALLOCATE_WIFI_LWIP"] = True
    d["MBEDTLS_INTERNAL_MEM_ALLOC"] = False
    d["MBEDTLS_EXTERNAL_MEM_ALLOC"] = True
    return json.dumps(d, indent=2, sort_keys=True) + "\n"


rw(os.path.join(ROOT, "sdkconfig.defaults"), defaults)
rw(os.path.join(ROOT, "sdkconfig.esp32s3_n16r8"), envcfg)
rw(os.path.join(BUILD_CFG, "sdkconfig.h"), hdr)
rw(os.path.join(BUILD_CFG, "sdkconfig.cmake"), cmake)
rw(os.path.join(BUILD_CFG, "sdkconfig.json"), jsonfn)

print("DONE")
