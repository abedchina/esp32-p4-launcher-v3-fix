/* Defaults for the microphone part of the BSP contract: a board without a
 * microphone (or not yet ported) has none. Boards with one override them. */
#include "bsp.h"

__attribute__((weak)) bool bsp_mic_present(void) { return false; }
__attribute__((weak)) size_t bsp_mic_read(int16_t *mono, size_t frames, uint32_t timeout_ms)
{
    (void)mono; (void)frames; (void)timeout_ms;
    return 0;
}
__attribute__((weak)) void bsp_mic_flush(void) {}
__attribute__((weak)) void bsp_mic_gain(int db) { (void)db; }
