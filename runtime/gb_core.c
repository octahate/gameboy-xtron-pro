#include "gb_core.h"
#include <string.h>

/* Lightweight Game Boy Channel 1 & 2 APU tracker -> hardware TIM1 PWM tone */
static uint8_t  g_apu_regs[0x30];
static uint8_t  g_ch1_on = 0, g_ch2_on = 0;
static uint8_t  g_ch1_vol = 0, g_ch2_vol = 0;
static uint16_t g_ch1_len = 0, g_ch2_len = 0;
static uint8_t  g_ch1_len_en = 0, g_ch2_len_en = 0;
static uint16_t g_ch1_freq = 0, g_ch2_freq = 0;
static uint8_t  g_ch1_env_cnt = 0, g_ch2_env_cnt = 0;
static uint8_t  g_ch1_env_dir = 0, g_ch2_env_dir = 0;
static uint8_t  g_ch1_env_per = 0, g_ch2_env_per = 0;

uint8_t audio_read(const uint16_t addr) {
    if (addr >= 0xFF10u && addr <= 0xFF3Fu) {
        if (addr == 0xFF26u) {
            uint8_t st = (g_apu_regs[0x16] & 0x80u) | 0x70u;
            if (g_ch1_on) st |= 0x01u;
            if (g_ch2_on) st |= 0x02u;
            return st;
        }
        return g_apu_regs[addr - 0xFF10u];
    }
    return 0xFFu;
}

void audio_write(const uint16_t addr, const uint8_t val) {
    if (addr < 0xFF10u || addr > 0xFF3Fu) return;
    g_apu_regs[addr - 0xFF10u] = val;

    switch (addr) {
        case 0xFF11u: g_ch1_len = 64u - (val & 0x3Fu); break;
        case 0xFF12u:
            g_ch1_vol = (val >> 4) & 0xFu;
            g_ch1_env_dir = (val >> 3) & 1u;
            g_ch1_env_per = val & 7u;
            if ((val & 0xF8u) == 0) g_ch1_on = 0;
            break;
        case 0xFF13u: g_ch1_freq = (uint16_t)((g_ch1_freq & 0x0700u) | val); break;
        case 0xFF14u:
            g_ch1_freq = (uint16_t)((g_ch1_freq & 0x00FFu) | ((uint16_t)(val & 7u) << 8));
            g_ch1_len_en = (val >> 6) & 1u;
            if (val & 0x80u) {
                g_ch1_on = ((g_apu_regs[0x02] & 0xF8u) != 0) ? 1u : 0u;
                g_ch1_vol = (g_apu_regs[0x02] >> 4) & 0xFu;
                g_ch1_env_cnt = g_ch1_env_per;
                if (g_ch1_len == 0) g_ch1_len = 64u;
            }
            break;
        case 0xFF16u: g_ch2_len = 64u - (val & 0x3Fu); break;
        case 0xFF17u:
            g_ch2_vol = (val >> 4) & 0xFu;
            g_ch2_env_dir = (val >> 3) & 1u;
            g_ch2_env_per = val & 7u;
            if ((val & 0xF8u) == 0) g_ch2_on = 0;
            break;
        case 0xFF18u: g_ch2_freq = (uint16_t)((g_ch2_freq & 0x0700u) | val); break;
        case 0xFF19u:
            g_ch2_freq = (uint16_t)((g_ch2_freq & 0x00FFu) | ((uint16_t)(val & 7u) << 8));
            g_ch2_len_en = (val >> 6) & 1u;
            if (val & 0x80u) {
                g_ch2_on = ((g_apu_regs[0x07] & 0xF8u) != 0) ? 1u : 0u;
                g_ch2_vol = (g_apu_regs[0x07] >> 4) & 0xFu;
                g_ch2_env_cnt = g_ch2_env_per;
                if (g_ch2_len == 0) g_ch2_len = 64u;
            }
            break;
        case 0xFF26u:
            if (!(val & 0x80u)) {
                g_ch1_on = 0; g_ch2_on = 0;
            }
            break;
        default: break;
    }
}

static void apu_frame_tick(void) {
    /* Approximate 256 Hz length (~4 ticks/frame) and 64 Hz envelope (~1 tick/frame) */
    if (g_ch1_on && g_ch1_len_en) {
        if (g_ch1_len > 4u) g_ch1_len -= 4u;
        else { g_ch1_len = 0; g_ch1_on = 0; }
    }
    if (g_ch2_on && g_ch2_len_en) {
        if (g_ch2_len > 4u) g_ch2_len -= 4u;
        else { g_ch2_len = 0; g_ch2_on = 0; }
    }
    if (g_ch1_on && g_ch1_env_per > 0) {
        if (g_ch1_env_cnt > 0) g_ch1_env_cnt--;
        if (g_ch1_env_cnt == 0) {
            g_ch1_env_cnt = g_ch1_env_per;
            if (g_ch1_env_dir && g_ch1_vol < 15u) g_ch1_vol++;
            else if (!g_ch1_env_dir && g_ch1_vol > 0u) g_ch1_vol--;
        }
    }
    if (g_ch2_on && g_ch2_env_per > 0) {
        if (g_ch2_env_cnt > 0) g_ch2_env_cnt--;
        if (g_ch2_env_cnt == 0) {
            g_ch2_env_cnt = g_ch2_env_per;
            if (g_ch2_env_dir && g_ch2_vol < 15u) g_ch2_vol++;
            else if (!g_ch2_env_dir && g_ch2_vol > 0u) g_ch2_vol--;
        }
    }
}

uint32_t gb_core_get_tone_hz(void) {
    if (!(g_apu_regs[0x16] & 0x80u)) return 0u;
    int pick = 0;
    if (g_ch1_on && g_ch1_vol > 0u) pick = 1;
    if (g_ch2_on && g_ch2_vol > 0u && (!pick || g_ch2_vol > g_ch1_vol)) pick = 2;
    if (!pick) return 0u;
    uint16_t raw = (pick == 1) ? g_ch1_freq : g_ch2_freq;
    if (raw >= 2046u) return 0u;
    uint32_t hz = 131072u / (uint32_t)(2048u - raw);
    if (hz < 30u || hz > 12000u) return 0u;
    return hz;
}

/* 128 KB SRAM ROM bank cache: slot 0 = permanent Bank 0, slots 1..7 = 7x16KB bank cache */
#define GB_CACHE_SLOTS 7u

static uint32_t     g_rom_size = 0;
static GbReadRomCb  g_read_cb  = NULL;
static GbDrawLineCb g_draw_cb  = NULL;

static uint8_t     *g_bank0 = NULL;
static uint8_t     *g_cache_base = NULL;
static uint32_t     g_cache_tag[GB_CACHE_SLOTS];
static uint32_t     g_cache_next = 0;
static uint32_t     g_last_bank = 0xFFFFFFFFu;
static const uint8_t *g_last_ptr = NULL;

static uint8_t __attribute__((noinline)) gb_rom_read_miss(uint32_t bank, uint32_t off) {
    for (uint32_t i = 0; i < GB_CACHE_SLOTS; i++) {
        if (g_cache_tag[i] == bank) {
            g_last_bank = bank;
            g_last_ptr = g_cache_base + (i << 14);
            return g_last_ptr[off];
        }
    }

    /* Cache miss: load 16 KB bank from external W25Q128 SPI flash */
    uint32_t slot = g_cache_next;
    g_cache_next = (g_cache_next + 1u) % GB_CACHE_SLOTS;
    uint8_t *dst = g_cache_base + (slot << 14);
    uint32_t rom_off = bank << 14;
    if (rom_off < g_rom_size && g_read_cb) {
        uint32_t n = g_read_cb(rom_off, dst, 16384u);
        if (n < 16384u) memset(dst + n, 0xFF, 16384u - n);
    } else {
        memset(dst, 0xFF, 16384u);
    }
    g_cache_tag[slot] = bank;
    g_last_bank = bank;
    g_last_ptr = dst;
    return dst[off];
}

static inline uint8_t gb_fast_rom0(uint16_t addr) {
    return g_bank0[addr];
}

static inline uint8_t gb_fast_romN(uint32_t bank, uint16_t off) {
    if (__builtin_expect(bank == g_last_bank, 1)) return g_last_ptr[off];
    return gb_rom_read_miss(bank, off);
}

static int g_core_view_mode = 0;

void gb_core_set_view_mode(int mode) {
    g_core_view_mode = mode & 3;
}

static inline int gb_line_visible(uint8_t ly) {
    if (g_core_view_mode == 0) return (ly % 9u) != 4u;
    if (g_core_view_mode == 1) return (ly >= 8u && ly < 136u);
    if (g_core_view_mode == 2) return (ly < 128u);
    return (ly >= 16u);
}

#define ENABLE_SOUND 1
#define ENABLE_LCD 1
#define PEANUT_GB_12_COLOUR 0
#define PEANUT_GB_HIGH_LCD_ACCURACY 0
#define PEANUT_GB_USE_INTRINSICS 1
#define PEANUT_GB_FAST_ROM_INLINE 1
#include "peanut_gb.h"

static struct gb_s  g_gb;
static uint8_t      g_cart_ram[32768];

static uint8_t gb_rom_read_cb(struct gb_s *gb, const uint_fast32_t addr) {
    (void)gb;
    if (addr < 0x4000u) return g_bank0[addr];
    return gb_fast_romN((uint32_t)(addr >> 14), (uint16_t)(addr & 0x3FFFu));
}

static uint8_t gb_cart_ram_read_cb(struct gb_s *gb, const uint_fast32_t addr) {
    (void)gb;
    return g_cart_ram[addr & 0x7FFFu];
}

static void gb_cart_ram_write_cb(struct gb_s *gb, const uint_fast32_t addr, const uint8_t val) {
    (void)gb;
    g_cart_ram[addr & 0x7FFFu] = val;
}

static void gb_error_cb(struct gb_s *gb, const enum gb_error_e err, const uint16_t val) {
    (void)gb; (void)err; (void)val;
}

static void gb_lcd_line_cb(struct gb_s *gb, const uint8_t *pixels, const uint_fast8_t line) {
    (void)gb;
    if (g_draw_cb) g_draw_cb(pixels, (uint8_t)line);
}

int gb_core_init(uint32_t rom_size, GbReadRomCb read_cb, GbDrawLineCb draw_cb, uint8_t *bank_cache_128k) {
    g_rom_size = rom_size;
    g_read_cb = read_cb;
    g_draw_cb = draw_cb;
    g_bank0 = bank_cache_128k;
    g_cache_base = bank_cache_128k + 16384u;
    for (uint32_t i = 0; i < GB_CACHE_SLOTS; i++) g_cache_tag[i] = 0xFFFFFFFFu;
    g_cache_next = 0;
    g_last_bank = 0xFFFFFFFFu;
    g_last_ptr = NULL;
    memset(g_cart_ram, 0, sizeof(g_cart_ram));
    memset(g_apu_regs, 0, sizeof(g_apu_regs));
    g_ch1_on = g_ch2_on = 0;

    /* Preload Bank 0 permanently into SRAM */
    if (g_read_cb) {
        uint32_t n = g_read_cb(0u, g_bank0, 16384u);
        if (n < 16384u) memset(g_bank0 + n, 0xFF, 16384u - n);
    }

    enum gb_init_error_e ret = gb_init(&g_gb, gb_rom_read_cb, gb_cart_ram_read_cb, gb_cart_ram_write_cb, gb_error_cb, NULL);
    if (ret != GB_INIT_NO_ERROR) return (int)ret;
    gb_init_lcd(&g_gb, gb_lcd_line_cb);
    return 0;
}

void gb_core_reset(void) {
    memset(g_apu_regs, 0, sizeof(g_apu_regs));
    g_ch1_on = g_ch2_on = 0;
    gb_reset(&g_gb);
}

void gb_core_set_joypad(uint8_t joypad_active_low) {
    g_gb.direct.joypad = joypad_active_low;
}

void gb_core_run_frame(void) {
    gb_run_frame(&g_gb);
    apu_frame_tick();
}

void gb_core_invalidate_cache(void) {
    for (uint32_t i = 0; i < GB_CACHE_SLOTS; i++) g_cache_tag[i] = 0xFFFFFFFFu;
    g_cache_next = 0;
    g_last_bank = 0xFFFFFFFFu;
    g_last_ptr = NULL;
}

typedef struct {
    uint32_t magic;      /* 0x53544247 ("GBTS") */
    uint32_t gb_size;    /* sizeof(struct gb_s) */
    uint8_t  apu_regs[0x30];
    uint8_t  ch1_on, ch2_on, ch1_vol, ch2_vol;
    uint16_t ch1_len, ch2_len;
    uint8_t  ch1_len_en, ch2_len_en;
    uint16_t ch1_freq, ch2_freq;
    uint8_t  ch1_env_cnt, ch2_env_cnt, ch1_env_dir, ch2_env_dir, ch1_env_per, ch2_env_per;
} GbStateBlobHdr;

uint32_t gb_core_state_size(void) {
    return (uint32_t)(sizeof(GbStateBlobHdr) + sizeof(struct gb_s) + sizeof(g_cart_ram));
}

uint32_t gb_core_save_state(uint8_t *dst, uint32_t max_len) {
    uint32_t need = gb_core_state_size();
    if (!dst || max_len < need) return 0u;

    GbStateBlobHdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic       = 0x53544247u;
    hdr.gb_size     = (uint32_t)sizeof(struct gb_s);
    memcpy(hdr.apu_regs, g_apu_regs, sizeof(g_apu_regs));
    hdr.ch1_on      = g_ch1_on;      hdr.ch2_on      = g_ch2_on;
    hdr.ch1_vol     = g_ch1_vol;     hdr.ch2_vol     = g_ch2_vol;
    hdr.ch1_len     = g_ch1_len;     hdr.ch2_len     = g_ch2_len;
    hdr.ch1_len_en  = g_ch1_len_en;  hdr.ch2_len_en  = g_ch2_len_en;
    hdr.ch1_freq    = g_ch1_freq;    hdr.ch2_freq    = g_ch2_freq;
    hdr.ch1_env_cnt = g_ch1_env_cnt; hdr.ch2_env_cnt = g_ch2_env_cnt;
    hdr.ch1_env_dir = g_ch1_env_dir; hdr.ch2_env_dir = g_ch2_env_dir;
    hdr.ch1_env_per = g_ch1_env_per; hdr.ch2_env_per = g_ch2_env_per;

    uint32_t off = 0u;
    memcpy(dst + off, &hdr, sizeof(hdr));         off += (uint32_t)sizeof(hdr);
    memcpy(dst + off, &g_gb, sizeof(g_gb));       off += (uint32_t)sizeof(g_gb);
    memcpy(dst + off, g_cart_ram, sizeof(g_cart_ram)); off += (uint32_t)sizeof(g_cart_ram);
    return off;
}

int gb_core_load_state(const uint8_t *src, uint32_t len) {
    uint32_t need = gb_core_state_size();
    if (!src || len < need) return -1;

    GbStateBlobHdr hdr;
    memcpy(&hdr, src, sizeof(hdr));
    if (hdr.magic != 0x53544247u || hdr.gb_size != (uint32_t)sizeof(struct gb_s)) return -2;

    /* Preserve live callback pointers so save states stay 100% valid across firmware rebuilds */
    uint8_t (*p_rom_read)(struct gb_s*, const uint_fast32_t) = g_gb.gb_rom_read;
    uint8_t (*p_ram_read)(struct gb_s*, const uint_fast32_t) = g_gb.gb_cart_ram_read;
    void    (*p_ram_write)(struct gb_s*, const uint_fast32_t, const uint8_t) = g_gb.gb_cart_ram_write;
    void    (*p_error)(struct gb_s*, const enum gb_error_e, const uint16_t) = g_gb.gb_error;
    void    (*p_ser_tx)(struct gb_s*, const uint8_t) = g_gb.gb_serial_tx;
    enum gb_serial_rx_ret_e (*p_ser_rx)(struct gb_s*, uint8_t*) = g_gb.gb_serial_rx;
    uint8_t (*p_boot)(struct gb_s*, const uint_fast16_t) = g_gb.gb_bootrom_read;
    void    (*p_draw)(struct gb_s*, const uint8_t*, const uint_fast8_t) = g_gb.display.lcd_draw_line;
    void    *p_priv = g_gb.direct.priv;

    uint32_t off = (uint32_t)sizeof(hdr);
    memcpy(&g_gb, src + off, sizeof(g_gb));       off += (uint32_t)sizeof(g_gb);
    memcpy(g_cart_ram, src + off, sizeof(g_cart_ram));

    g_gb.gb_rom_read           = p_rom_read;
    g_gb.gb_cart_ram_read      = p_ram_read;
    g_gb.gb_cart_ram_write     = p_ram_write;
    g_gb.gb_error              = p_error;
    g_gb.gb_serial_tx          = p_ser_tx;
    g_gb.gb_serial_rx          = p_ser_rx;
    g_gb.gb_bootrom_read       = p_boot;
    g_gb.display.lcd_draw_line = p_draw;
    g_gb.direct.priv           = p_priv;
    g_gb.direct.joypad         = 0xFFu;

    memcpy(g_apu_regs, hdr.apu_regs, sizeof(g_apu_regs));
    g_ch1_on      = hdr.ch1_on;      g_ch2_on      = hdr.ch2_on;
    g_ch1_vol     = hdr.ch1_vol;     g_ch2_vol     = hdr.ch2_vol;
    g_ch1_len     = hdr.ch1_len;     g_ch2_len     = hdr.ch2_len;
    g_ch1_len_en  = hdr.ch1_len_en;  g_ch2_len_en  = hdr.ch2_len_en;
    g_ch1_freq    = hdr.ch1_freq;    g_ch2_freq    = hdr.ch2_freq;
    g_ch1_env_cnt = hdr.ch1_env_cnt; g_ch2_env_cnt = hdr.ch2_env_cnt;
    g_ch1_env_dir = hdr.ch1_env_dir; g_ch2_env_dir = hdr.ch2_env_dir;
    g_ch1_env_per = hdr.ch1_env_per; g_ch2_env_per = hdr.ch2_env_per;
    return 0;
}
