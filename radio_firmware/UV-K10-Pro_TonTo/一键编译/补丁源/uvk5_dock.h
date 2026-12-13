/* UV-K5 / ESP32 remote controller - CAT (DOCK) injection for UV-K10 Pro
 * (TonTo / F4HWN Fusion v7.0.0, PY32F071)
 *
 * Adds the two classic-DOCK commands the ESP32 remote needs:
 *   0x0801  simulate key (incl. PTT hold/release)
 *   0x0803  screen dump in PvtTony incremental format
 *
 * Byte layout matches the ESP32 side (uvk5_proto.*):
 *   0x0801 request params: [key:u8][pad:u8][timestamp:u32]  (after Header_t)
 *                          key = KEY_PTT(16) to key down, KEY_INVALID(19) to release
 *   0x0803 request params: [diff:u8]  (1 = incremental, 0 = full)
 *   0x0803 reply payload : [Diff:u8] + N x [byte:u8][col:u8][line:u8]
 *                          Diff=0 -> client clears screen first; Diff=1 -> patch
 *                          col 0..127, line 0..7
 *                          (line0 = gStatusLine, line1..7 = gFrameBuffer[0..6])
 *
 * Compiled only when ENABLE_UVK5_DOCK is defined.
 * Adapted from the K1/Dondji v5.3.1 injection (same protocol, v7 API).
 */
#ifndef APP_UVK5_DOCK_H
#define APP_UVK5_DOCK_H

#include <stdint.h>

#ifdef ENABLE_UVK5_DOCK

/* Called from UART_HandleCommand() for opcode 0x0801.
 * pBuffer points at the de-obfuscated command buffer (Header_t first). */
void UVK5_DOCK_CMD_0801(uint32_t Port, const uint8_t *pBuffer);

/* Called from UART_HandleCommand() for opcode 0x0803. */
void UVK5_DOCK_CMD_0803(uint32_t Port, const uint8_t *pBuffer);

/* Called from APP_TimeSlice10ms() every 10ms: PTT watchdog auto-release. */
void UVK5_DOCK_Tick(void);

/* Return the currently injected hold key (KEY_INVALID when none).
 * Called at the top of KEYBOARD_Poll(). */
uint8_t UVK5_DOCK_GetHoldKey(void);

#endif /* ENABLE_UVK5_DOCK */

#endif /* APP_UVK5_DOCK_H */
