#include "uvk5_proto.h"
#include <string.h>

// 16 字节混淆表 (与固件 Obfuscation[16] 完全一致)
const uint8_t uvk5_obf[16] = {
    0x16, 0x6C, 0x14, 0xE6, 0x2E, 0x91, 0x0D, 0x40,
    0x21, 0x35, 0xD5, 0x40, 0x13, 0x03, 0xE9, 0x80
};

// CRC-16/XMODEM: poly 0x1021, init 0x0000, 无反射, 无末异或
uint16_t uvk5_crc16_xmodem(const uint8_t *data, size_t len) {
    uint16_t crc = 0x0000;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int b = 0; b < 8; b++) {
            if (crc & 0x8000)
                crc = (uint16_t)((crc << 1) ^ 0x1021);
            else
                crc = (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static inline uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static inline void wr_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}
static inline void wr_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

size_t uvk5_build_frame(uint16_t opcode, const uint8_t *params, size_t param_len,
                        uint8_t *out, size_t out_size) {
    if (param_len > UVK5_FRAME_MAX_PARAMS)
        return 0;
    const size_t size = 4 + param_len;          // payload 字节数
    const size_t total = size + 8;              // 整帧长度
    if (total > out_size)
        return 0;

    // 1) 明文 payload = opcode + param_len + params
    uint8_t payload[4 + UVK5_FRAME_MAX_PARAMS];
    wr_u16(payload + 0, opcode);
    wr_u16(payload + 2, (uint16_t)param_len);
    if (param_len)
        memcpy(payload + 4, params, param_len);

    // 2) CRC 只对明文 payload
    uint16_t crc = uvk5_crc16_xmodem(payload, size);

    // 3) obf(payload + CRC), 索引从 payload 首字节起 0
    //    body 至少 size+2 = (4+param_len)+2 字节
    uint8_t body[4 + UVK5_FRAME_MAX_PARAMS + 2];
    memcpy(body, payload, size);
    body[size] = (uint8_t)(crc & 0xFF);
    body[size + 1] = (uint8_t)(crc >> 8);
    for (size_t i = 0; i < size + 2; i++)
        body[i] ^= uvk5_obf[i % 16];

    // 4) 组帧
    size_t idx = 0;
    out[idx++] = 0xAB;
    out[idx++] = 0xCD;
    out[idx++] = (uint8_t)(size & 0xFF);
    out[idx++] = (uint8_t)(size >> 8);
    memcpy(out + idx, body, size + 2);
    idx += size + 2;
    out[idx++] = 0xDC;
    out[idx++] = 0xBA;
    return idx;
}

void uvk5_parser_reset(uvk5_parser_t *p) {
    p->pos = 0;
    p->need = 0;
    p->sync = 0;
    p->ui_sync = 0;
}

// 上游 0xB5 UI 元素帧: [0xB5, type, val1, val2, val3, len] (本电台 type 6/8 无 data)
// ui_sync: 1..5 = 已收头字节数 (buf[0..5]), 收满 6 字节立即校验并输出。
static bool feed_ui(uvk5_parser_t *p, uint8_t byte, uvk5_ui_frame_t *ui) {
    if (p->ui_sync == 0 || p->ui_sync > 5) return false;
    // ui_sync=1 时 buf[0]=0xB5 已存; 之后 5 字节头依次落 buf[1..5]
    p->buf[p->ui_sync] = byte;
    p->ui_sync++;
    if (p->ui_sync != 6) return false;

    const uint8_t type = p->buf[1];
    const uint8_t len  = p->buf[5];
    // 本电台固件只推 type 6(状态行) / 8(S表), 兼容上游 type 10(DTMF);
    // 上游 nicsure 全部 UI 类型也仅 0..10。任何其它 type 说明是把标准
    // CAT 帧混淆载荷里的 0xB5 字节误当成了 UI 头, 立刻放弃这 6 字节
    // 重新同步 AB CD, 绝不吞掉后续整帧 (曾致 0x051B 超时)。
    if ((type != 6 && type != 8 && type != 10) ||
        (type == 6 && len > 250)) {   // 电量 len = mV/40, 满电约 200
        p->ui_sync = 0;
        return false;
    }
    p->ui_sync = 0;
    if (ui) {
        ui->type = type;
        ui->val1 = p->buf[2];
        ui->val2 = p->buf[3];
        ui->val3 = p->buf[4];
        ui->len  = len;
        memset(ui->data, 0, sizeof(ui->data));
        ui->valid = true;
    }
    return false;
}

static bool feed_std(uvk5_parser_t *p, uint8_t byte, uvk5_frame_t *frame) {
    switch (p->sync) {
    case 0: // 找 0xAB
        if (byte == 0xAB) {
            p->buf[0] = byte;
            p->pos = 1;
            p->sync = 1;
        }
        return false;
    case 1: // 找 0xCD
        if (byte == 0xCD) {
            p->buf[1] = byte;
            p->pos = 2;
            p->sync = 2;
        } else if (byte == 0xAB) {
            p->buf[0] = byte;
            p->pos = 1;              // 重新同步
        } else {
            uvk5_parser_reset(p);
        }
        return false;
    case 2: // Size 低字节
        p->buf[2] = byte;
        p->pos = 3;
        p->sync = 3;
        return false;
    case 3: { // Size 高字节
        p->buf[3] = byte;
        p->pos = 4;
        size_t size = (size_t)p->buf[2] | ((size_t)p->buf[3] << 8);
        p->need = size + 8;
        if (size < 4 || p->need > sizeof(p->buf)) {
            uvk5_parser_reset(p);
            return false;
        }
        p->sync = 4;
        return false;
    }
    default: // 收集中
        if (p->pos < sizeof(p->buf))
            p->buf[p->pos++] = byte;
        if (p->pos < p->need)
            return false;

        // 整帧到手
        bool ok = false;
        if (p->buf[p->need - 2] == 0xDC && p->buf[p->need - 1] == 0xBA) {
            const size_t size = p->need - 8;
            // 反混淆 payload (XOR 可逆, 直接在解析缓冲上进行, 免去大栈拷贝)
            uint8_t *plain = p->buf + 4;
            for (size_t i = 0; i < size; i++)
                plain[i] ^= uvk5_obf[i % 16];
            uint16_t opcode = rd_u16(plain);
            uint16_t plen = rd_u16(plain + 2);
            if (plen <= size - 4) {
                if (opcode == UVK5_CMD_SCREEN) {
                    // 0x0803 屏幕转储: 载荷可远超 254 字节 (最大 ~3KB)。
                    // 数据留在解析缓冲内, 以 ext 指针交给调用方即时消费;
                    // 长度以线格式 Size 为准 (固件的 plen 字段不含 Diff 字节)。
                    frame->opcode = opcode;
                    frame->param_len = (uint16_t)(size - 4);
                    frame->ext = plain + 4;
                    frame->ext_len = (uint16_t)(size - 4);
                    frame->valid = true;
                    ok = true;
                } else if (plen <= UVK5_FRAME_MAX_PARAMS) {
                    frame->opcode = opcode;
                    frame->param_len = plen;
                    memcpy(frame->params, plain + 4, plen);
                    frame->ext = NULL;
                    frame->ext_len = 0;
                    frame->valid = true;
                    ok = true;
                }
            }
        }
        uvk5_parser_reset(p);
        return ok;
    }
}

bool uvk5_parser_feed_ui(uvk5_parser_t *p, uint8_t byte,
                         uvk5_frame_t *frame, uvk5_ui_frame_t *ui) {
    if (p->ui_sync != 0) {
        feed_ui(p, byte, ui);
        return false;   // UI 帧始终返回 false, 与 rx_task 的 if/else if 分支约定一致
    }
    if (p->sync == 0 && byte == 0xB5) {
        p->ui_sync = 1;
        p->buf[0] = byte;
        return false;
    }
    return feed_std(p, byte, frame);
}

bool uvk5_parser_feed(uvk5_parser_t *p, uint8_t byte, uvk5_frame_t *frame) {
    return uvk5_parser_feed_ui(p, byte, frame, NULL);
}

/* ================= 载荷构建助手 ================= */

size_t uvk5_params_set_vfo(uint8_t *out, size_t cap,
                           uint32_t rx_hz, uint32_t offset_hz,
                           uint16_t ctcss_tenths, uint8_t dir,
                           uint8_t narrow, uint8_t power) {
    if (cap < 13) return 0;
    wr_u32(out + 0, rx_hz);
    wr_u32(out + 4, offset_hz);
    wr_u16(out + 8, ctcss_tenths);
    out[10] = dir;
    out[11] = narrow;
    out[12] = power;
    return 13;
}

size_t uvk5_params_read_reg(uint8_t *out, size_t cap, uint16_t reg) {
    if (cap < 4) return 0;
    wr_u16(out + 0, 1);     // count
    wr_u16(out + 2, reg);
    return 4;
}

size_t uvk5_params_write_reg(uint8_t *out, size_t cap, uint16_t reg, uint16_t val) {
    if (cap < 6) return 0;
    wr_u16(out + 0, 1);     // count
    wr_u16(out + 2, reg);
    wr_u16(out + 4, val);
    return 6;
}

size_t uvk5_params_key(uint8_t *out, size_t cap, uint8_t key, uint32_t session) {
    if (cap < 6) return 0;
    out[0] = key;
    out[1] = 0;
    wr_u32(out + 2, session);
    return 6;
}

size_t uvk5_params_eeprom_read(uint8_t *out, size_t cap,
                               uint16_t offset, uint8_t size, uint32_t session) {
    if (cap < 8) return 0;
    wr_u16(out + 0, offset);
    out[2] = size;
    out[3] = 0;
    wr_u32(out + 4, session);
    return 8;
}

size_t uvk5_params_eeprom_write(uint8_t *out, size_t cap,
                                uint16_t offset, const uint8_t *data, size_t len,
                                uint32_t session) {
    if (len == 0 || (len % 8) != 0) return 0;   // 固件按 8 字节块写
    if (cap < 8 + len) return 0;
    wr_u16(out + 0, offset);
    out[2] = (uint8_t)len;
    out[3] = 0;                                  // bAllowPassword
    wr_u32(out + 4, session);
    memcpy(out + 8, data, len);
    return 8 + len;
}

size_t uvk5_params_hello(uint8_t *out, size_t cap, uint32_t session) {
    if (cap < 4) return 0;
    wr_u32(out, session);
    return 4;
}
