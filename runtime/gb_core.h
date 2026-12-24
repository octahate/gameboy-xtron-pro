#pragma once

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t (*GbReadRomCb)(uint32_t offset, uint8_t *dst, uint32_t len);
typedef void (*GbDrawLineCb)(const uint8_t *pixels, uint8_t line);

/* Initialize Game Boy emulator with a ROM of `rom_size` bytes backed by `read_cb`
 * and a 128 KB SRAM bank cache buffer (`bank_cache_128k`). Returns 0 on success. */
int gb_core_init(uint32_t rom_size, GbReadRomCb read_cb, GbDrawLineCb draw_cb, uint8_t *bank_cache_128k);

/* Reset current Game Boy game */
void gb_core_reset(void);

/* Set Game Boy joypad bits (1 = released, 0 = pressed — standard Peanut-GB active-low mask) */
void gb_core_set_joypad(uint8_t joypad_active_low);

/* Set active view mode (0=FIT, 1=MID, 2=TOP, 3=BOT) so PPU skips off-screen scanlines */
void gb_core_set_view_mode(int mode);

/* Run one full Game Boy frame (~59.73 Hz, 70,224 cycles) */
void gb_core_run_frame(void);

/* Query current synthesized melody tone frequency (Hz, 0 = silent) from Ch1/Ch2 APU */
uint32_t gb_core_get_tone_hz(void);

/* Save/restore complete emulator state (CPU + WRAM + VRAM + OAM + HRAM + MBC + 32KB Cart RAM + APU).
 * Safe across firmware rebuilds (preserves live callback pointers).
 * Returns exact serialized byte count on success, or 0 on error. */
uint32_t gb_core_state_size(void);
uint32_t gb_core_save_state(uint8_t *dst, uint32_t max_len);
int      gb_core_load_state(const uint8_t *src, uint32_t len);
void     gb_core_invalidate_cache(void);

#ifdef __cplusplus
}
#endif
