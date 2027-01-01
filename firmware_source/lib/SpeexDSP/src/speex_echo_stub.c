/* Stub: preprocess.c calls speex_echo_get_residual() when an echo canceller
 * state is attached. This project uses AGC + noise suppression only (no AEC),
 * so st->echo_state is always NULL and this function is never reached.
 * Provide a no-op definition to satisfy the linker without pulling in mdf.c. */
#include "config.h"
#include "arch.h"
#include "speex/speex_echo.h"

void speex_echo_get_residual(SpeexEchoState *st, spx_word32_t *Yout, int len)
{
    (void)st;
    (void)Yout;
    (void)len;
}
