/* UV-K5 / ESP32 remote controller - CAT (DOCK) injection for UV-K10 Pro
 * (TonTo / F4HWN Fusion v7.0.0, PY32F071)
 *
 * Self-contained implementation: builds the CAT reply frames itself via the
 * public UART_Send(), so it does not depend on uart.c's static SendReply().
 *
 * Protocol (byte-compatible with ESP32 uvk5_proto.*):
 *   frame: AB CD | Size:u16 | obf( [opcode:u16][plen:u16][payload...] ) | DC BA
 *   footer: [obf[Size%16]^0xFF][obf[(Size+1)%16]^0xFF] DC BA
 *   obf: 16-byte rolling XOR, index 0 at payload start
 *
 *   ESP32 parser ignores CRC; it takes plain+4 .. size-4 as the payload.
 *   For 0x0803 the first payload byte is [Diff], then N x [byte][col][line].
 *
 * v7 differences from K1/Dondji v5.3.1 injection:
 *   - UART_Send() signature is (const void *buf, uint32_t size) -- no Port arg.
 *   - Frame buffer goes out on the physical UART port only (Port 0).
 *   - gFrameBuffer is [7][128] + gStatusLine[128] = 8 rows x 128 cols.
 *   - KEY_PTT=16 / KEY_INVALID=19 confirmed in v7 keyboard.h.
 */

#include <string.h>

#include "board.h"
#include "driver/crc.h"
#include "driver/keyboard.h"
#include "driver/st7565.h"
#if defined(ENABLE_UART)
    #include "driver/uart.h"
#endif

#include "uvk5_dock.h"

#ifdef ENABLE_UVK5_DOCK

/* Must match uart.c Obfuscation[] exactly (same table in K1 and v7). */
static const uint8_t UVK5_OBF[16] =
{
    0x16, 0x6C, 0x14, 0xE6, 0x2E, 0x91, 0x0D, 0x40,
    0x21, 0x35, 0xD5, 0x40, 0x13, 0x03, 0xE9, 0x80
};

/* Injected key surfaced to KEYBOARD_Poll via UVK5_DOCK_GetHoldKey().
 * - PTT: held continuously until KEY_INVALID or watchdog (Hold=1).
 * - other keys: one-shot, returned for a few polls to pass debounce (Hold=0). */
static volatile uint8_t gUVK5_InjectKey   = KEY_INVALID;
static volatile uint8_t gUVK5_InjectHold  = 0;
static volatile uint8_t gUVK5_InjectCount = 0;
/* Watchdog: counts 10ms ticks since the last PTT key-down refresh. */
static volatile uint16_t gUVK5_PttTicks = 0;
/* Auto-release after 5 s with no PTT refresh from ESP32 (safety). */
#define UVK5_PTT_TIMEOUT_10MS   (500u)
/* Polls to hold a one-shot non-PTT key (~60ms at 10ms/scan) for debounce. */
#define UVK5_ONESHOT_POLLS      (6u)

/* Previous screen frame for incremental diff. 0xFF = never captured. */
static uint8_t gUVK5_LastFrame[8][128];
static bool    gUVK5_HaveLast = false;

/* ---- frame transmit ---------------------------------------------------- */

/* Send a CAT reply. pPayload = [opcode:u16][plen:u16][data...], nPayload bytes.
 * The frame Size field = nPayload (payload excluding CRC, matching uart.c).
 * Footer padding follows uart.c SendReply() convention (obf ^ 0xFF).
 * v7 UART_Send() has no Port parameter; ignore non-physical ports. */
static void UVK5_SendReply(uint32_t Port, const uint8_t *pPayload, uint16_t nPayload)
{
    uint8_t frame[8 + 4 + 8 * 128 * 3 + 4]; /* header + max payload + footer */
    uint16_t size = nPayload;
    uint16_t i;

    if (Port != 0u) {
        /* Project uses the physical UART port only (UART_PORT_UART == 0). */
        return;
    }

    frame[0] = 0xAB;
    frame[1] = 0xCD;
    frame[2] = (uint8_t)(size & 0xFF);
    frame[3] = (uint8_t)(size >> 8);

    /* obfuscate payload in place into frame[4..] */
    for (i = 0; i < size; i++)
        frame[4 + i] = pPayload[i] ^ UVK5_OBF[i % 16];

    /* footer padding: obf(size+i) ^ 0xFF */
    frame[4 + size + 0] = UVK5_OBF[(size + 0) % 16] ^ 0xFF;
    frame[4 + size + 1] = UVK5_OBF[(size + 1) % 16] ^ 0xFF;
    frame[4 + size + 2] = 0xDC;
    frame[4 + size + 3] = 0xBA;

    UART_Send(frame, 4 + size + 4);
}

/* ---- 0x0801 simulate key ----------------------------------------------- */

void UVK5_DOCK_CMD_0801(uint32_t Port, const uint8_t *pBuffer)
{
    /* pBuffer -> Header_t (4 bytes): [ID:u16][Size:u16]
     * params: pBuffer[4]=key, [5]=pad, [6..9]=timestamp */
    const uint8_t raw = pBuffer[4];
    const uint8_t key = raw & 0x1F; /* low 5 bits, masks off click/release flags */

    (void)Port;

    if (key == KEY_PTT) {
        gUVK5_InjectKey   = KEY_PTT;   /* key down: hold until release */
        gUVK5_InjectHold  = 1;
        gUVK5_PttTicks    = 0;         /* feed watchdog */
    } else if (key == KEY_INVALID) {
        gUVK5_InjectKey   = KEY_INVALID; /* key up */
        gUVK5_InjectHold  = 0;
        gUVK5_InjectCount = 0;
        gUVK5_PttTicks    = 0;
    } else {
        /* Non-PTT key: one-shot, repeated for a few polls to pass the 10ms
         * debounce in app.c. Self-contained, independent of the firmware's
         * K5VIEWER-gated gKeyFromSerial (which explicitly blocks KEY_PTT). */
        gUVK5_InjectKey   = key;
        gUVK5_InjectHold  = 0;
        gUVK5_InjectCount = UVK5_ONESHOT_POLLS;
    }
}

uint8_t UVK5_DOCK_GetHoldKey(void)
{
    if (gUVK5_InjectKey == KEY_INVALID)
        return KEY_INVALID;
    if (gUVK5_InjectHold)
        return gUVK5_InjectKey;               /* PTT: held */
    if (gUVK5_InjectCount > 0) {
        gUVK5_InjectCount--;                  /* one-shot: countdown */
        return gUVK5_InjectKey;
    }
    gUVK5_InjectKey = KEY_INVALID;            /* one-shot done -> release */
    return KEY_INVALID;
}

void UVK5_DOCK_Tick(void)
{
    if (gUVK5_InjectHold && gUVK5_InjectKey == KEY_PTT) {
        if (++gUVK5_PttTicks >= UVK5_PTT_TIMEOUT_10MS) {
            gUVK5_InjectKey  = KEY_INVALID;   /* watchdog: force PTT up */
            gUVK5_InjectHold = 0;
            gUVK5_PttTicks   = 0;
        }
    }
}

/* ---- 0x0803 screen dump ------------------------------------------------ */

void UVK5_DOCK_CMD_0803(uint32_t Port, const uint8_t *pBuffer)
{
    /* params: pBuffer[4] = diff (1=incremental, 0=full) */
    const uint8_t diff = pBuffer[4];
    /* reply payload buffer: [opcode][plen][Diff][byte][col][line]... */
    uint8_t payload[8 + 8 * 128 * 3];
    uint16_t w = 0;
    uint8_t line, col;
    uint16_t plen;

    /* opcode 0x0803, plen placeholder (patched after we know data length) */
    payload[w++] = 0x03; payload[w++] = 0x08;   /* 0x0803 little endian */
    payload[w++] = 0x00; payload[w++] = 0x00;   /* plen, patched below */
    payload[w++] = diff ? 1 : 0;                /* Diff byte */

    for (line = 0; line < 8; line++) {
        const uint8_t *src = (line == 0)
            ? gStatusLine
            : gFrameBuffer[line - 1];
        for (col = 0; col < 128; col++) {
            uint8_t v = src[col];
            /* Always track current value for the next diff, even when skipping. */
            if (diff != 0 && gUVK5_HaveLast && v == gUVK5_LastFrame[line][col]) {
                continue; /* incremental: skip unchanged columns */
            }
            gUVK5_LastFrame[line][col] = v;
            if (v == 0 && diff == 0) {
                continue; /* full frame: skip all-zero columns (PvtTony style) */
            }
            payload[w++] = v;
            payload[w++] = col;
            payload[w++] = line;
        }
    }
    gUVK5_HaveLast = true;

    /* plen = data length excluding the Diff byte (ESP32 uses size-4 anyway) */
    plen = (uint16_t)(w - 4 - 1);
    payload[2] = (uint8_t)(plen & 0xFF);
    payload[3] = (uint8_t)(plen >> 8);

    UVK5_SendReply(Port, payload, w);
}

#endif /* ENABLE_UVK5_DOCK */
