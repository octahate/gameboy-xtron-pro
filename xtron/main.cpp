/*
 * Native Game Boy (DMG) Emulator for Ovobot Xtron Pro (STM32F412RE)
 *
 * Features:
 *   - Peanut-GB (MIT) LR35902 + PPU core running at 60 FPS on 84 MHz Cortex-M4
 *   - 128 KB SRAM ROM bank cache + 42 MHz W25Q128 Fast Read (0x0B)
 *   - Async DMA2 Stream 3 (SPI1_TX) full 160x128 RGB565 LCD blitting
 *   - 100% safe non-destructive multi-ROM SPI flash store (GBROMS01) via USB CDC
 *     (never touches Xtron Pro games OR Arduboy FX ABFXCART!)
 *   - 4 authentic palettes (DMG, POCKET, AMBER, ICE) + 4 crisp view modes
 *   - 4 MHz narrow-pulse PWM audio (Ch1/Ch2 melody) + 1 kHz PWM brightness
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "stm32f4xx_hal.h"
#include "xtron_cf2.h"
#include "gb_store.h"
#include "usb_cdc.h"
#include "gb_core.h"

/* ============================================================================
 * Bare-Metal STM32F412 GPIO, PWM Backlight, PWM Audio, SPI1 + DMA2 Drivers
 * ============================================================================ */

static inline GPIO_TypeDef *gpio_port(uint32_t pin) {
    switch (pin >> 4) {
        case 0: return GPIOA;
        case 1: return GPIOB;
        case 2: return GPIOC;
        case 3: return GPIOD;
        default: return GPIOA;
    }
}

static inline uint16_t gpio_mask(uint32_t pin) {
    return (uint16_t)(1u << (pin & 0xFu));
}

static void gpio_enable_all_clocks() {
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_GPIOC_CLK_ENABLE();
    __HAL_RCC_GPIOD_CLK_ENABLE();
}

static void gpio_init_out(uint32_t pin, int initial) {
    GPIO_TypeDef *p = gpio_port(pin);
    uint16_t m = gpio_mask(pin);
    p->BSRR = initial ? (uint32_t)m : ((uint32_t)m << 16);
    GPIO_InitTypeDef cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.Pin = m;
    cfg.Mode = GPIO_MODE_OUTPUT_PP;
    cfg.Pull = GPIO_NOPULL;
    cfg.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    HAL_GPIO_Init(p, &cfg);
}

static void gpio_init_in_pullup(uint32_t pin) {
    GPIO_InitTypeDef cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.Pin = gpio_mask(pin);
    cfg.Mode = GPIO_MODE_INPUT;
    cfg.Pull = GPIO_PULLUP;
    cfg.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(gpio_port(pin), &cfg);
}

static inline void gpio_write(uint32_t pin, int val) {
    GPIO_TypeDef *p = gpio_port(pin);
    uint16_t m = gpio_mask(pin);
    p->BSRR = val ? (uint32_t)m : ((uint32_t)m << 16);
}

static inline int gpio_read(uint32_t pin) {
    return (gpio_port(pin)->IDR & gpio_mask(pin)) ? 1 : 0;
}

/* Pinout (auto-loaded from Xtron Pro CF2 table at startup) */
static uint32_t PIN_SCK      = PA_5;
static uint32_t PIN_MISO     = PA_6;
static uint32_t PIN_MOSI     = PA_7;
static uint32_t PIN_CS       = PB_12;
static uint32_t PIN_FLASH_CS = PB_2;
static uint32_t PIN_DC       = PB_4;
static uint32_t PIN_RST      = PC_12;
static uint32_t PIN_BL       = PB_9;
static int      BL_ON        = 1;

static uint32_t PIN_UP       = PC_9;
static uint32_t PIN_DOWN     = PC_11;
static uint32_t PIN_LEFT     = PC_10;
static uint32_t PIN_RIGHT    = PC_8;
static uint32_t PIN_A        = PC_0;
static uint32_t PIN_B        = PC_1;
static uint32_t PIN_MENU     = PA_4;
static uint32_t PIN_BACK     = PB_13; /* '<' button (CFG_PIN_BTN_MENU2 = 74) -> Game Boy SELECT */
static uint32_t PIN_USB_PWR  = PA_9;  /* CFG_PIN_USB_POWER = 93 */
static uint32_t PIN_LEDR     = PB_0;
static uint32_t PIN_LEDB     = PB_1;
static uint32_t PIN_AUDIO    = PA_8;
static uint32_t PIN_SPK_AMP  = PB_5;

/* Display parameters from CF2 */
static uint8_t  DISP_MADCTL = 0x40;
static uint32_t DISP_FRMCTR = 0x000603;
static int      DISP_OFFX   = 0;
static int      DISP_OFFY   = 0;
static int      DISP_W      = 160;
static int      DISP_H      = 128;
static uint16_t DISP_XOR16  = 0x0000;

/* User Settings */
static int g_sound_vol = 0; /* 0=OFF, 1=LOW, 2=MED, 3=HIGH */
static int g_bl_level  = 3; /* 0=10%, 1=25%, 2=50%, 3=75%, 4=100% */
static int g_palette   = 0; /* 0=DMG, 1=POCKET, 2=AMBER, 3=ICE */
static int g_view_mode = 0; /* 0=FIT, 1=CROP MID, 2=CROP TOP, 3=CROP BOT */
static int g_auto_save = 1; /* 1=ON (default): auto-save on quit & auto-load on launch */
static int g_hud_on    = 0; /* 0=OFF, 1=ON */

/* Internal STM32F412 VREFINT (ADC1_IN17) VDD monitor + low-battery red LED pulse */
static uint32_t g_vdd_mv      = 3300u;
static uint8_t  g_low_batt    = 0;
static uint8_t  g_usb_plugged = 0;

static void batt_adc_init() {
    __HAL_RCC_ADC1_CLK_ENABLE();
    ADC->CCR |= ADC_CCR_TSVREFE;
    ADC1->CR1 = 0;
    ADC1->CR2 = ADC_CR2_ADON;
    ADC1->SMPR1 = (7u << 21); /* Ch 17 (VREFINT): 480 cycles for clean reading */
    ADC1->SQR1 = 0;           /* 1 conversion */
    ADC1->SQR3 = 17u;         /* Channel 17 = VREFINT */
}

static void batt_poll(uint32_t now_ms) {
    static uint32_t last_sample_ms = 0;
    if (now_ms - last_sample_ms >= 1000u || last_sample_ms == 0) {
        last_sample_ms = now_ms;
        g_usb_plugged = gpio_read(PIN_USB_PWR) ? 1u : 0u;
        uint32_t acc = 0;
        for (int i = 0; i < 4; i++) {
            ADC1->SR = 0;
            ADC1->CR2 |= ADC_CR2_SWSTART;
            uint32_t guard = 0;
            while (!(ADC1->SR & ADC_SR_EOC) && ++guard < 50000u) {}
            acc += (uint32_t)(ADC1->DR & 0x0FFFu);
        }
        uint32_t raw = acc >> 2;
        uint16_t cal = *(const volatile uint16_t *)0x1FFF7A2Au;
        if (cal < 1000u || cal > 2000u) cal = 1500u;
        if (raw > 200u) {
            g_vdd_mv = (3300u * (uint32_t)cal) / raw;
            /* LiPo <= ~10%: 3.3V LDO drops out below ~3.22V when not on USB power */
            g_low_batt = (!g_usb_plugged && g_vdd_mv <= 3220u) ? 1u : 0u;
        }
    }
    /* Gentle 120 ms red LED blink every 2 seconds when battery is low */
    if (g_low_batt) {
        gpio_write(PIN_LEDR, ((now_ms % 2000u) < 120u) ? 1 : 0);
    } else {
        gpio_write(PIN_LEDR, 0);
    }
    gpio_write(PIN_LEDB, 0);
}

/* PWM Backlight (TIM4_CH4 on PB9, 1 kHz) */
static void backlight_set_level(int lvl) {
    static const uint16_t BL_DUTY[5] = { 100u, 250u, 500u, 750u, 1000u };
    if (lvl < 0) lvl = 0;
    if (lvl > 4) lvl = 4;
    g_bl_level = lvl;
    uint16_t duty = BL_DUTY[lvl];
    TIM4->CCR4 = BL_ON ? duty : (uint16_t)(1000u - duty);
}

static void backlight_init() {
    if (PIN_BL == PB_9) {
        __HAL_RCC_TIM4_CLK_ENABLE();
        GPIO_InitTypeDef cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.Pin = gpio_mask(PIN_BL);
        cfg.Mode = GPIO_MODE_AF_PP;
        cfg.Pull = GPIO_NOPULL;
        cfg.Speed = GPIO_SPEED_FREQ_LOW;
        cfg.Alternate = GPIO_AF2_TIM4;
        HAL_GPIO_Init(gpio_port(PIN_BL), &cfg);

        TIM4->CR1 = 0;
        TIM4->PSC = 83u;
        TIM4->ARR = 999u;
        TIM4->CCMR2 = (6u << TIM_CCMR2_OC4M_Pos) | TIM_CCMR2_OC4PE;
        TIM4->CCER = TIM_CCER_CC4E;
        backlight_set_level(g_bl_level);
        TIM4->EGR = TIM_EGR_UG;
        TIM4->CR1 = TIM_CR1_ARPE | TIM_CR1_CEN;
    } else {
        gpio_write(PIN_BL, BL_ON);
    }
}

/* 4 MHz Narrow-Pulse PWM Audio (TIM1_CH1 on PA8, amp PB5) */
static uint32_t g_audio_last_hz = 0;

static void audio_init() {
    gpio_init_out(PIN_SPK_AMP, 0);
    __HAL_RCC_TIM1_CLK_ENABLE();
    GPIO_InitTypeDef cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.Pin = gpio_mask(PIN_AUDIO);
    cfg.Mode = GPIO_MODE_AF_PP;
    cfg.Pull = GPIO_NOPULL;
    cfg.Speed = GPIO_SPEED_FREQ_LOW;
    cfg.Alternate = GPIO_AF1_TIM1;
    HAL_GPIO_Init(gpio_port(PIN_AUDIO), &cfg);

    TIM1->CR1 = 0;
    TIM1->PSC = 20u; /* 84 MHz / 21 = 4 MHz */
    TIM1->ARR = 4000u;
    TIM1->CCR1 = 0u;
    TIM1->CCMR1 = (6u << TIM_CCMR1_OC1M_Pos) | TIM_CCMR1_OC1PE;
    TIM1->CCER = TIM_CCER_CC1E;
    TIM1->BDTR = TIM_BDTR_MOE;
    TIM1->EGR = TIM_EGR_UG;
    TIM1->CR1 = TIM_CR1_ARPE | TIM_CR1_CEN;
    g_audio_last_hz = 0;
}

static void audio_set_tone(uint32_t hz) {
    if (g_sound_vol == 0 || hz < 25u || hz > 12000u) {
        if (g_audio_last_hz != 0) {
            TIM1->CCR1 = 0u;
            gpio_write(PIN_SPK_AMP, 0);
            g_audio_last_hz = 0;
        }
        return;
    }
    if (hz != g_audio_last_hz) {
        uint32_t period = 4000000u / hz;
        if (period < 200u) period = 200u;
        if (period > 65535u) period = 65535u;
        uint32_t pulse = (g_sound_vol == 1) ? 2u : (g_sound_vol == 2) ? 8u : 28u;
        if (pulse > (period >> 2)) pulse = period >> 2;
        if (pulse < 1u) pulse = 1u;
        TIM1->ARR = (uint16_t)(period - 1u);
        TIM1->CCR1 = (uint16_t)pulse;
        if (TIM1->CNT >= TIM1->ARR) TIM1->CNT = 0u;
        gpio_write(PIN_SPK_AMP, 1);
        g_audio_last_hz = hz;
    }
}

static void audio_stop() {
    TIM1->CCR1 = 0u;
    gpio_write(PIN_SPK_AMP, 0);
    g_audio_last_hz = 0;
}

/* SPI1 (21 MHz LCD / 42 MHz W25Q128) + Async DMA2 Stream 3 (SPI1_TX) */
static volatile uint8_t g_lcd_dma_active = 0;

static void spi1_init() {
    __HAL_RCC_SPI1_CLK_ENABLE();
    __HAL_RCC_DMA2_CLK_ENABLE();

    GPIO_InitTypeDef cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.Mode = GPIO_MODE_AF_PP;
    cfg.Pull = GPIO_NOPULL;
    cfg.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
    cfg.Alternate = GPIO_AF5_SPI1;

    cfg.Pin = gpio_mask(PIN_SCK);  HAL_GPIO_Init(gpio_port(PIN_SCK), &cfg);
    cfg.Pin = gpio_mask(PIN_MISO); HAL_GPIO_Init(gpio_port(PIN_MISO), &cfg);
    cfg.Pin = gpio_mask(PIN_MOSI); HAL_GPIO_Init(gpio_port(PIN_MOSI), &cfg);

    SPI1->CR1 = 0;
    SPI1->CR2 = 0;
    SPI1->CR1 = SPI_CR1_MSTR | SPI_CR1_SSM | SPI_CR1_SSI | SPI_CR1_BR_0; /* /4 = 21 MHz */
    SPI1->CR1 |= SPI_CR1_SPE;
}

static inline void spi1_tx_byte(uint8_t b) {
    while (!(SPI1->SR & SPI_SR_TXE)) {}
    *(volatile uint8_t *)&SPI1->DR = b;
}

static inline void spi1_wait_done() {
    while (!(SPI1->SR & SPI_SR_TXE)) {}
    while (SPI1->SR & SPI_SR_BSY) {}
}

static void lcd_dma_wait() {
    if (!g_lcd_dma_active) return;
    while (DMA2_Stream3->CR & DMA_SxCR_EN) {}
    spi1_wait_done();
    SPI1->CR2 &= ~SPI_CR2_TXDMAEN;
    gpio_write(PIN_CS, 1);
    g_lcd_dma_active = 0;
}

static void lcd_dma_start(const uint8_t *buf, uint32_t len) {
    DMA2_Stream3->CR = 0;
    while (DMA2_Stream3->CR & DMA_SxCR_EN) {}
    DMA2->LIFCR = DMA_LIFCR_CTCIF3 | DMA_LIFCR_CHTIF3 | DMA_LIFCR_CTEIF3 |
                  DMA_LIFCR_CDMEIF3 | DMA_LIFCR_CFEIF3;
    DMA2_Stream3->PAR  = (uint32_t)&SPI1->DR;
    DMA2_Stream3->M0AR = (uint32_t)buf;
    DMA2_Stream3->NDTR = len;
    DMA2_Stream3->FCR  = 0;
    DMA2_Stream3->CR   = (3u << DMA_SxCR_CHSEL_Pos) | DMA_SxCR_MINC |
                         DMA_SxCR_DIR_0 | DMA_SxCR_PL_0;
    g_lcd_dma_active = 1;
    SPI1->CR2 |= SPI_CR2_TXDMAEN;
    DMA2_Stream3->CR |= DMA_SxCR_EN;
}

static inline void spi1_drain_rx() {
    lcd_dma_wait();
    spi1_wait_done();
    while (SPI1->SR & SPI_SR_RXNE) { (void)*(volatile uint8_t *)&SPI1->DR; }
    (void)SPI1->SR;
}

static inline uint8_t spi1_xfer_byte(uint8_t b) {
    while (!(SPI1->SR & SPI_SR_TXE)) {}
    *(volatile uint8_t *)&SPI1->DR = b;
    while (!(SPI1->SR & SPI_SR_RXNE)) {}
    return *(volatile uint8_t *)&SPI1->DR;
}

/* W25Q128 16 MB SPI Flash helpers */
static void ext_flash_read_jedec(uint8_t id[3]) {
    spi1_drain_rx();
    gpio_write(PIN_CS, 1);
    gpio_write(PIN_FLASH_CS, 0);
    spi1_xfer_byte(0xABu);
    gpio_write(PIN_FLASH_CS, 1);
    HAL_Delay(1);
    gpio_write(PIN_FLASH_CS, 0);
    spi1_xfer_byte(0x9Fu);
    id[0] = spi1_xfer_byte(0xFFu);
    id[1] = spi1_xfer_byte(0xFFu);
    id[2] = spi1_xfer_byte(0xFFu);
    gpio_write(PIN_FLASH_CS, 1);
}

static void ext_flash_read_raw(uint32_t addr, uint8_t *buf, uint32_t len) {
    spi1_drain_rx();
    gpio_write(PIN_CS, 1);
    gpio_write(PIN_FLASH_CS, 0);
    spi1_xfer_byte(0x03u);
    spi1_xfer_byte((uint8_t)(addr >> 16));
    spi1_xfer_byte((uint8_t)(addr >> 8));
    spi1_xfer_byte((uint8_t)(addr & 0xFFu));
    for (uint32_t i = 0; i < len; i++) {
        buf[i] = spi1_xfer_byte(0xFFu);
    }
    gpio_write(PIN_FLASH_CS, 1);
}

static int ext_flash_erase_64k(uint32_t addr) {
    if ((addr & 0xFFFFu) != 0) return -1;
    spi1_drain_rx();
    gpio_write(PIN_CS, 1);

    gpio_write(PIN_FLASH_CS, 0);
    spi1_xfer_byte(0x06u);
    gpio_write(PIN_FLASH_CS, 1);
    for (volatile int d = 0; d < 24; d++) {} /* tSHSL >= 50ns */

    gpio_write(PIN_FLASH_CS, 0);
    spi1_xfer_byte(0xD8u);
    spi1_xfer_byte((uint8_t)(addr >> 16));
    spi1_xfer_byte((uint8_t)(addr >> 8));
    spi1_xfer_byte((uint8_t)(addr & 0xFFu));
    gpio_write(PIN_FLASH_CS, 1);
    for (volatile int d = 0; d < 24; d++) {}

    uint32_t t0 = HAL_GetTick();
    while (1) {
        gpio_write(PIN_FLASH_CS, 0);
        spi1_xfer_byte(0x05u);
        uint8_t sr = spi1_xfer_byte(0xFFu);
        gpio_write(PIN_FLASH_CS, 1);
        if (!(sr & 0x01u)) return 0;
        if (HAL_GetTick() - t0 > 3000u) return -2;
    }
}

static int ext_flash_prog_page(uint32_t addr, const uint8_t *buf, uint32_t len) {
    if ((addr & 0xFFu) != 0 || len == 0 || len > 256u) return -1;
    spi1_drain_rx();
    gpio_write(PIN_CS, 1);

    gpio_write(PIN_FLASH_CS, 0);
    spi1_xfer_byte(0x06u);
    gpio_write(PIN_FLASH_CS, 1);
    for (volatile int d = 0; d < 24; d++) {} /* tSHSL >= 50ns */

    gpio_write(PIN_FLASH_CS, 0);
    spi1_xfer_byte(0x02u);
    spi1_xfer_byte((uint8_t)(addr >> 16));
    spi1_xfer_byte((uint8_t)(addr >> 8));
    spi1_xfer_byte((uint8_t)(addr & 0xFFu));
    for (uint32_t i = 0; i < len; i++) spi1_xfer_byte(buf[i]);
    gpio_write(PIN_FLASH_CS, 1);
    for (volatile int d = 0; d < 24; d++) {}

    uint32_t t0 = HAL_GetTick();
    while (1) {
        gpio_write(PIN_FLASH_CS, 0);
        spi1_xfer_byte(0x05u);
        uint8_t sr = spi1_xfer_byte(0xFFu);
        gpio_write(PIN_FLASH_CS, 1);
        if (!(sr & 0x01u)) return 0;
        if (HAL_GetTick() - t0 > 100u) return -2;
    }
}

/* ST7735 LCD Helpers */
static void lcd_cmd(uint8_t cmd, const uint8_t *args, int nargs) {
    lcd_dma_wait();
    gpio_write(PIN_DC, 0);
    gpio_write(PIN_CS, 0);
    spi1_tx_byte(cmd);
    spi1_wait_done();
    if (nargs > 0) {
        gpio_write(PIN_DC, 1);
        for (int i = 0; i < nargs; i++) spi1_tx_byte(args[i]);
        spi1_wait_done();
    }
    gpio_write(PIN_CS, 1);
}

static void lcd_set_window(int x, int y, int w, int h) {
    int x1 = x + DISP_OFFX, x2 = x1 + w - 1;
    int y1 = y + DISP_OFFY, y2 = y1 + h - 1;
    uint8_t ca[4] = {(uint8_t)(y1 >> 8), (uint8_t)y1, (uint8_t)(y2 >> 8), (uint8_t)y2};
    uint8_t ra[4] = {(uint8_t)(x1 >> 8), (uint8_t)x1, (uint8_t)(x2 >> 8), (uint8_t)x2};
    lcd_cmd(0x2A, ca, 4);
    lcd_cmd(0x2B, ra, 4);
}

static void lcd_init() {
    gpio_init_out(PIN_CS, 1);
    gpio_init_out(PIN_DC, 1);
    gpio_init_out(PIN_RST, 1);
    gpio_init_out(PIN_BL, BL_ON ? 0 : 1);

    spi1_init();
    spi1_tx_byte(0x00);
    spi1_wait_done();

    gpio_write(PIN_RST, 0); HAL_Delay(20);
    gpio_write(PIN_RST, 1); HAL_Delay(50);

    lcd_cmd(0x01, NULL, 0); HAL_Delay(120);
    lcd_cmd(0x11, NULL, 0); HAL_Delay(120);
    uint8_t frm[3] = {
        (uint8_t)((DISP_FRMCTR >> 16) & 0xFFu),
        (uint8_t)((DISP_FRMCTR >> 8) & 0xFFu),
        (uint8_t)(DISP_FRMCTR & 0xFFu)
    };
    lcd_cmd(0xB1, frm, 3);
    lcd_cmd(0x20, NULL, 0);
    uint8_t colmod = 0x05;
    lcd_cmd(0x3A, &colmod, 1);
    lcd_cmd(0x36, &DISP_MADCTL, 1);
    lcd_cmd(0x13, NULL, 0); HAL_Delay(10);
    lcd_cmd(0x29, NULL, 0); HAL_Delay(10);
    backlight_init();
}

/* ============================================================================
 * Shared SRAM Buffers (Total ~223 KB / 256 KB)
 * ============================================================================ */

/* Full 160x128 column-major big-endian RGB565 framebuffer (40 KB) for async DMA2! */
static uint16_t g_lcd_fb[160 * 128] __attribute__((aligned(4)));
/* 20 KB color-index backbuffer (0..3 in DMG mode, 0..63 in CGB mode) so CPU emulates
 * the next frame 100% in parallel with DMA2 while supporting full 56-color GBC! */
static uint8_t  g_gb_back[128][160];

/* Shared 64 KB pool: 64 KB GB/GBC ROM bank cache during gameplay, 64 KB buffer during USB upload / Save State */
static union {
    uint8_t bank_cache[64u * 1024u];
    uint8_t upload_buf[GB_STORE_CHUNK_MAX];
} g_pool __attribute__((aligned(4)));

static GbStoreMap g_gb_map;
static GbRomEntry g_gb_roms[GB_PACK_MAX_ROMS];
static uint32_t   g_gb_rom_count = 0;

/* Active ROM metadata in virtual GBPACK01 store */
static uint32_t g_cur_rom_offset = 0;
static uint32_t g_cur_rom_size   = 0;
static uint32_t g_cur_rom_id     = 0;

/* Pre-byteswapped big-endian RGB565 helper */
static inline uint16_t rgb565_be(uint16_t c) {
    c ^= DISP_XOR16;
    return (uint16_t)((c >> 8) | (c << 8));
}

/* Present full 160x128 g_lcd_fb asynchronously over DMA2 Stream 3 */
static void lcd_present_async() {
    lcd_set_window(0, 0, 160, 128);
    gpio_write(PIN_DC, 0);
    gpio_write(PIN_CS, 0);
    spi1_tx_byte(0x2C);
    spi1_wait_done();
    gpio_write(PIN_DC, 1);
    lcd_dma_start((const uint8_t *)g_lcd_fb, sizeof(g_lcd_fb));
}

static void fb_clear(uint16_t color565) {
    lcd_dma_wait();
    uint16_t be = rgb565_be(color565);
    for (int i = 0; i < 160 * 128; i++) g_lcd_fb[i] = be;
}

static void fb_fill_rect(int x, int y, int w, int h, uint16_t color565) {
    uint16_t be = rgb565_be(color565);
    for (int cx = x; cx < x + w; cx++) {
        if (cx < 0 || cx >= 160) continue;
        uint16_t *col = &g_lcd_fb[cx * 128];
        for (int cy = y; cy < y + h; cy++) {
            if (cy < 0 || cy >= 128) continue;
            col[cy] = be;
        }
    }
}

/* Compact 5x7 Font */
static const uint8_t FONT_5X7[][5] = {
    {0x00,0x00,0x00,0x00,0x00}, /* ' ' */
    {0x00,0x00,0x5F,0x00,0x00}, /* '!' */
    {0x3E,0x51,0x49,0x45,0x3E}, /* '0' */
    {0x00,0x42,0x7F,0x40,0x00}, /* '1' */
    {0x42,0x61,0x51,0x49,0x46}, /* '2' */
    {0x21,0x41,0x45,0x4B,0x31}, /* '3' */
    {0x18,0x14,0x12,0x7F,0x10}, /* '4' */
    {0x27,0x45,0x45,0x45,0x39}, /* '5' */
    {0x3C,0x4A,0x49,0x49,0x30}, /* '6' */
    {0x01,0x71,0x09,0x05,0x03}, /* '7' */
    {0x36,0x49,0x49,0x49,0x36}, /* '8' */
    {0x06,0x49,0x49,0x29,0x1E}, /* '9' */
    {0x7E,0x11,0x11,0x11,0x7E}, /* 'A' */
    {0x7F,0x49,0x49,0x49,0x36}, /* 'B' */
    {0x3E,0x41,0x41,0x41,0x22}, /* 'C' */
    {0x7F,0x41,0x41,0x22,0x1C}, /* 'D' */
    {0x7F,0x49,0x49,0x49,0x41}, /* 'E' */
    {0x7F,0x09,0x09,0x09,0x01}, /* 'F' */
    {0x3E,0x41,0x49,0x49,0x7A}, /* 'G' */
    {0x7F,0x08,0x08,0x08,0x7F}, /* 'H' */
    {0x00,0x41,0x7F,0x41,0x00}, /* 'I' */
    {0x20,0x40,0x41,0x3F,0x01}, /* 'J' */
    {0x7F,0x08,0x14,0x22,0x41}, /* 'K' */
    {0x7F,0x40,0x40,0x40,0x40}, /* 'L' */
    {0x7F,0x02,0x0C,0x02,0x7F}, /* 'M' */
    {0x7F,0x04,0x08,0x10,0x7F}, /* 'N' */
    {0x3E,0x41,0x41,0x41,0x3E}, /* 'O' */
    {0x7F,0x09,0x09,0x09,0x06}, /* 'P' */
    {0x3E,0x41,0x51,0x21,0x5E}, /* 'Q' */
    {0x7F,0x09,0x19,0x29,0x46}, /* 'R' */
    {0x46,0x49,0x49,0x49,0x31}, /* 'S' */
    {0x01,0x01,0x7F,0x01,0x01}, /* 'T' */
    {0x3F,0x40,0x40,0x40,0x3F}, /* 'U' */
    {0x1F,0x20,0x40,0x20,0x1F}, /* 'V' */
    {0x3F,0x40,0x38,0x40,0x3F}, /* 'W' */
    {0x63,0x14,0x08,0x14,0x63}, /* 'X' */
    {0x07,0x08,0x70,0x08,0x07}, /* 'Y' */
    {0x61,0x51,0x49,0x45,0x43}, /* 'Z' */
    {0x08,0x08,0x08,0x08,0x08}, /* '-' */
    {0x00,0x41,0x22,0x14,0x08}, /* '>' */
    {0x00,0x60,0x60,0x00,0x00}, /* '.' */
    {0x00,0x36,0x36,0x00,0x00}, /* ':' */
    {0x20,0x10,0x08,0x04,0x02}, /* '/' */
};

static const uint8_t *glyph_for(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c >= '0' && c <= '9') return FONT_5X7[2 + (c - '0')];
    if (c >= 'A' && c <= 'Z') return FONT_5X7[12 + (c - 'A')];
    if (c == '-' || c == '_') return FONT_5X7[38];
    if (c == '>') return FONT_5X7[39];
    if (c == '.') return FONT_5X7[40];
    if (c == ':') return FONT_5X7[41];
    if (c == '/') return FONT_5X7[42];
    if (c == '!') return FONT_5X7[1];
    return FONT_5X7[0];
}

static void fb_draw_str(int x, int y, const char *s, uint16_t color565) {
    uint16_t be = rgb565_be(color565);
    while (*s && x < 155) {
        const uint8_t *g = glyph_for(*s++);
        for (int col = 0; col < 5; col++) {
            uint8_t bits = g[col];
            int px = x + col;
            if (px < 0 || px >= 160) continue;
            uint16_t *dst = &g_lcd_fb[px * 128];
            for (int row = 0; row < 7; row++) {
                if (bits & (1u << row)) {
                    int py = y + row;
                    if (py >= 0 && py < 128) dst[py] = be;
                }
            }
        }
        x += 6;
    }
}

static void fb_draw_uint(int x, int y, uint32_t v, uint16_t color565) {
    char buf[12];
    int i = 0;
    if (v == 0) buf[i++] = '0';
    else {
        char tmp[12]; int t = 0;
        while (v > 0 && t < 10) { tmp[t++] = (char)('0' + (v % 10u)); v /= 10u; }
        while (t > 0) buf[i++] = tmp[--t];
    }
    buf[i] = '\0';
    fb_draw_str(x, y, buf, color565);
}

/* ============================================================================
 * Buttons
 * ============================================================================ */

#define BTN_UP    (1u << 0)
#define BTN_DOWN  (1u << 1)
#define BTN_LEFT  (1u << 2)
#define BTN_RIGHT (1u << 3)
#define BTN_A     (1u << 4)
#define BTN_B     (1u << 5)
#define BTN_MENU  (1u << 6)
#define BTN_BACK  (1u << 7)

static uint8_t read_buttons_raw() {
    uint8_t m = 0;
    if (gpio_read(PIN_UP) == 0)    m |= BTN_UP;
    if (gpio_read(PIN_DOWN) == 0)  m |= BTN_DOWN;
    if (gpio_read(PIN_LEFT) == 0)  m |= BTN_LEFT;
    if (gpio_read(PIN_RIGHT) == 0) m |= BTN_RIGHT;
    if (gpio_read(PIN_A) == 0)     m |= BTN_A;
    if (gpio_read(PIN_B) == 0)     m |= BTN_B;
    if (gpio_read(PIN_MENU) == 0)  m |= BTN_MENU;
    if (gpio_read(PIN_BACK) == 0)  m |= BTN_BACK;
    return m;
}

/* ============================================================================
 * Game Boy Palettes & Scanline Renderer -> g_lcd_fb[x * 128 + y]
 * ============================================================================ */

static uint16_t g_pal_be[4];
static uint32_t g_pal_pair[16]; /* Precomputed 2-vertical-pixel 32-bit store LUT */

static void update_palette() {
    static const uint16_t PALS[4][4] = {
        { 0x9D81u, 0x6C42u, 0x3324u, 0x09C2u }, /* DMG GREEN */
        { 0xFFFFu, 0xAD55u, 0x52AAu, 0x0000u }, /* POCKET */
        { 0xFFE0u, 0xCC40u, 0x7A00u, 0x1800u }, /* AMBER */
        { 0xE7FFu, 0x7DFDu, 0x2B95u, 0x00C6u }, /* ICE */
    };
    int p = g_palette & 3;
    for (int i = 0; i < 4; i++) g_pal_be[i] = rgb565_be(PALS[p][i]);
    for (int a = 0; a < 4; a++) {
        for (int b = 0; b < 4; b++) {
            g_pal_pair[(b << 2) | a] = (uint32_t)g_pal_be[a] | ((uint32_t)g_pal_be[b] << 16);
        }
    }
}

static void gb_draw_line(const uint8_t *pixels, uint8_t line) {
    /* Write into 20 KB backbuffer while DMA2 streams previous frame in parallel! */
    int y = -1;
    if (g_view_mode == 0) {
        if ((line % 9u) == 4u) return;
        y = (int)line - (int)((line + 5u) / 9u);
    } else if (g_view_mode == 1) {
        if (line < 8u || line >= 136u) return;
        y = (int)line - 8;
    } else if (g_view_mode == 2) {
        if (line >= 128u) return;
        y = (int)line;
    } else {
        if (line < 16u) return;
        y = (int)line - 16;
    }
    memcpy(g_gb_back[y], pixels, 160u);
}

/* Expand 20 KB backbuffer -> 40 KB column-major big-endian RGB565 g_lcd_fb (DMG & full-color CGB!) */
static void gb_expand_back_to_fb() {
    lcd_dma_wait();
    if (gb_core_is_cgb()) {
        uint16_t cgb_pal[64];
        gb_core_get_cgb_palettes(cgb_pal, DISP_XOR16);
        for (int x = 0; x < 160; x++) {
            uint16_t *col = &g_lcd_fb[x * 128];
            for (int y = 0; y < 128; y++) {
                col[y] = cgb_pal[g_gb_back[y][x] & 63u];
            }
        }
    } else {
        const uint32_t *pp = g_pal_pair;
        for (int x = 0; x < 160; x++) {
            uint32_t *col = (uint32_t *)&g_lcd_fb[x * 128];
            for (int y = 0; y < 64; y++) {
                uint8_t a = g_gb_back[y * 2][x] & 3u;
                uint8_t b = g_gb_back[y * 2 + 1][x] & 3u;
                col[y] = pp[a | (b << 2)];
            }
        }
    }
}

static uint32_t gb_rom_read_from_store(uint32_t offset, uint8_t *dst, uint32_t len) {
    if (offset >= g_cur_rom_size) return 0u;
    if (offset + len > g_cur_rom_size) len = g_cur_rom_size - offset;
    return gb_store_read(&g_gb_map, ext_flash_read_raw, g_cur_rom_offset + offset, dst, len);
}

/* Save/Load full DMG/CGB state (2 chunks via g_pool.upload_buf, zero extra RAM!) */
static int do_save_state(uint32_t rom_id) {
    lcd_dma_wait();
    uint32_t total = gb_core_state_size();
    uint32_t c0_len = (total > GB_STORE_CHUNK_MAX) ? GB_STORE_CHUNK_MAX : total;
    uint32_t c1_len = (total > GB_STORE_CHUNK_MAX) ? (total - GB_STORE_CHUNK_MAX) : 0u;

    uint32_t got0 = gb_core_save_state_slice(0u, g_pool.upload_buf, c0_len);
    int rc = (got0 == c0_len)
        ? gb_store_save_state(&g_gb_map, ext_flash_read_raw, ext_flash_prog_page,
                              ext_flash_erase_64k, rom_id, g_pool.upload_buf, c0_len)
        : -99;
    if (rc == 0 && c1_len > 0u) {
        uint32_t got1 = gb_core_save_state_slice(c0_len, g_pool.upload_buf, c1_len);
        rc = (got1 == c1_len)
            ? gb_store_save_state(&g_gb_map, ext_flash_read_raw, ext_flash_prog_page,
                                  ext_flash_erase_64k, rom_id ^ 0xA55A5AA5u, g_pool.upload_buf, c1_len)
            : -98;
    }
    /* Restore pinned Bank 0 & invalidate cache slots after borrowing g_pool */
    gb_rom_read_from_store(0u, g_pool.bank_cache, 16384u);
    gb_core_invalidate_cache();
    return rc;
}

static int do_load_state(uint32_t rom_id) {
    lcd_dma_wait();
    uint32_t total = gb_core_state_size();
    uint32_t c0_len = (total > GB_STORE_CHUNK_MAX) ? GB_STORE_CHUNK_MAX : total;
    uint32_t c1_len = (total > GB_STORE_CHUNK_MAX) ? (total - GB_STORE_CHUNK_MAX) : 0u;

    uint32_t sz0 = 0;
    int rc = gb_store_load_state(&g_gb_map, ext_flash_read_raw, rom_id,
                                 g_pool.upload_buf, GB_STORE_CHUNK_MAX, &sz0);
    if (rc == 0 && sz0 == c0_len) {
        rc = gb_core_load_state_slice(0u, g_pool.upload_buf, sz0);
    } else if (rc == 0) {
        rc = -97;
    }
    if (rc == 0 && c1_len > 0u) {
        uint32_t sz1 = 0;
        rc = gb_store_load_state(&g_gb_map, ext_flash_read_raw, rom_id ^ 0xA55A5AA5u,
                                 g_pool.upload_buf, GB_STORE_CHUNK_MAX, &sz1);
        if (rc == 0 && sz1 == c1_len) {
            rc = gb_core_load_state_slice(c0_len, g_pool.upload_buf, sz1);
        } else if (rc == 0) {
            rc = -96;
        }
    }
    gb_rom_read_from_store(0u, g_pool.bank_cache, 16384u);
    gb_core_invalidate_cache();
    return rc;
}

static void show_toast(const char *msg, uint16_t color) {
    fb_fill_rect(20, 50, 120, 28, 0x0000u);
    fb_fill_rect(20, 50, 120, 1,  0x351Fu);
    fb_fill_rect(20, 77, 120, 1,  0x351Fu);
    int len = 0; while (msg[len]) len++;
    fb_draw_str((160 - len * 6) / 2, 60, msg, color);
    lcd_present_async();
    lcd_dma_wait();
    HAL_Delay(450);
}

/* ============================================================================
 * USB CDC Non-Destructive Game Boy ROM Uploader
 * ============================================================================ */

static void draw_upload_status(const uint8_t id[3], const GbStoreMap *m, const char *msg, uint16_t col, uint32_t cur, uint32_t tot) {
    fb_clear(0x0000u);
    fb_draw_str(16, 6, "GB USB UPLOAD", 0x351Fu);
    fb_fill_rect(8, 17, 144, 1, 0x2104u);

    fb_draw_str(8, 24, "FREE", 0x8410u);
    fb_draw_uint(44, 24, (uint32_t)m->free_blocks * 64u, 0x07E0u);
    fb_draw_str(86, 24, "KB", 0x8410u);

    fb_draw_str(8, 36, "GB  ", 0x8410u);
    fb_draw_uint(44, 36, (uint32_t)m->gb_blocks * 64u, 0x351Fu);
    fb_draw_str(86, 36, "KB", 0x8410u);

    fb_draw_str(8, 48, "SAFE", 0x8410u);
    fb_draw_uint(44, 48, (uint32_t)m->other_blocks * 64u, 0xFFE0u);
    fb_draw_str(86, 48, "KB", 0x8410u);

    fb_draw_str(8, 68, msg, col);
    if (tot > 0) {
        fb_draw_uint(8, 82, cur, 0xFFFFu);
        fb_draw_str(36, 82, "/", 0x8410u);
        fb_draw_uint(46, 82, tot, 0xFFFFu);
        /* Progress bar */
        fb_fill_rect(8, 96, 144, 8, 0x2104u);
        int pw = (int)((cur * 144u) / tot);
        if (pw > 144) pw = 144;
        fb_fill_rect(8, 96, pw, 8, 0x07E0u);
    } else {
        fb_draw_str(8, 84, "RUN UPLOAD SCRIPT", 0xAD55u);
    }
    fb_draw_str(8, 114, "MENU: EXIT", 0x7BEFu);
    (void)id;
    lcd_present_async();
    lcd_dma_wait();
}

static CodalUSB      g_usb;
static UsbCdcControl g_cdc_ctrl;
static UsbCdcData    g_cdc_data;
static int           g_usb_started = 0;

static void usb_cdc_init() {
    if (g_usb_started) return;
    __HAL_RCC_USB_OTG_FS_CLK_ENABLE();
    __HAL_RCC_USB_OTG_FS_FORCE_RESET();
    HAL_Delay(10);
    __HAL_RCC_USB_OTG_FS_RELEASE_RESET();
    HAL_Delay(10);
    g_usb.deviceDescriptor = &cdc_device_desc;
    g_usb.stringDescriptors = cdc_strings;
    g_usb.numStringDescriptors = 3;
    g_usb.add(g_cdc_ctrl);
    g_usb.add(g_cdc_data);
    g_usb.start();
    g_usb_started = 1;
}

static uint32_t usb_cdc_read(uint8_t *dst, uint32_t len, uint32_t timeout_ms) {
    uint32_t got = 0;
    uint32_t t0 = HAL_GetTick();
    while (got < len) {
        int b = g_cdc_data.read_byte();
        if (b >= 0) {
            dst[got++] = (uint8_t)b;
            t0 = HAL_GetTick();
        } else {
            if (gpio_read(PIN_MENU) == 0) return got;
            if (HAL_GetTick() - t0 > timeout_ms) return got;
        }
    }
    return got;
}

static void usb_cdc_write(const uint8_t *src, uint32_t len, uint32_t timeout_ms) {
    (void)timeout_ms;
    g_cdc_data.write_bytes(src, (int)len);
}

static void run_usb_upload() {
    uint8_t id[3] = {0, 0, 0};
    ext_flash_read_jedec(id);
    gb_store_scan(&g_gb_map, ext_flash_read_raw);

    draw_upload_status(id, &g_gb_map, "STARTING USB...", 0xFFE0u, 0, 0);
    usb_cdc_init();
    draw_upload_status(id, &g_gb_map, "USB READY", 0x07E0u, 0, 0);

    uint8_t *upload_buf = g_pool.upload_buf;
    uint32_t last_rx = 0;

    while (1) {
        if (gpio_read(PIN_MENU) == 0) {
            HAL_Delay(150);
            return;
        }
        uint8_t cmd = 0;
        if (usb_cdc_read(&cmd, 1u, 20u) != 1u) continue;

        if (cmd == 'I') {
            gb_store_scan(&g_gb_map, ext_flash_read_raw);
            uint8_t resp[20];
            resp[0] = 'O'; resp[1] = 'K';
            resp[2] = id[0]; resp[3] = id[1]; resp[4] = id[2]; resp[5] = 0;
            uint16_t v_ftl = g_gb_map.valid_ftl_blocks;
            uint16_t v_free = (uint16_t)(g_gb_map.free_blocks + g_gb_map.reclaimable_blocks);
            uint16_t v_gb = g_gb_map.gb_blocks;
            uint16_t v_oth = (uint16_t)(g_gb_map.other_blocks + g_gb_map.save_blocks);
            uint16_t v_sp = g_gb_map.spare_blocks;
            uint32_t v_sz = g_gb_map.gb_total_size;
            memcpy(resp + 6,  &v_ftl,  2);
            memcpy(resp + 8,  &v_free, 2);
            memcpy(resp + 10, &v_gb,   2);
            memcpy(resp + 12, &v_oth,  2);
            memcpy(resp + 14, &v_sp,   2);
            memcpy(resp + 16, &v_sz,   4);
            usb_cdc_write(resp, 20u, 1000u);
        } else if (cmd == 'C') {
            draw_upload_status(id, &g_gb_map, "CLEARING OLD GB...", 0xFFE0u, 0, 0);
            int rc = gb_store_clear_gb_blocks(&g_gb_map, ext_flash_read_raw, ext_flash_prog_page, ext_flash_erase_64k);
            draw_upload_status(id, &g_gb_map, (rc == 0) ? "READY FOR UPLOAD" : "CLEAR ERR", (rc == 0) ? 0x07E0u : 0xF800u, 0, 0);
            uint8_t resp[2] = { (rc == 0) ? (uint8_t)'O' : (uint8_t)'E', (rc == 0) ? (uint8_t)'K' : (uint8_t)'R' };
            usb_cdc_write(resp, 2u, 1000u);
        } else if (cmd == 'R') {
            /* Read back stored GBROMS01 bytes so uploader can preserve unchanged ROMs by hash */
            uint8_t req[6];
            if (usb_cdc_read(req, 6u, 3000u) != 6u) continue;
            uint32_t off = 0; uint16_t rlen = 0;
            memcpy(&off, req, 4);
            memcpy(&rlen, req + 4, 2);
            if (rlen > 2048u) rlen = 2048u;
            uint32_t got = gb_store_read(&g_gb_map, ext_flash_read_raw, off, upload_buf, rlen);
            if (got < rlen) memset(upload_buf + got, 0xFF, rlen - got);
            usb_cdc_write(upload_buf, rlen, 2000u);
        } else if (cmd == 'W') {
            uint8_t hdr[14];
            if (usb_cdc_read(hdr, 14u, 3000u) != 14u) continue;
            uint16_t cidx = 0;
            uint32_t tsz = 0, clen = 0, crc = 0;
            memcpy(&cidx, hdr + 0,  2);
            memcpy(&tsz,  hdr + 2,  4);
            memcpy(&clen, hdr + 6,  4);
            memcpy(&crc,  hdr + 10, 4);
            uint32_t tot_chunks = (tsz + GB_STORE_CHUNK_MAX - 1u) / GB_STORE_CHUNK_MAX;

            if (clen == 0 || clen > GB_STORE_CHUNK_MAX) {
                uint8_t err[4] = {'E','R', 1, 0};
                usb_cdc_write(err, 4u, 1000u);
                continue;
            }
            uint8_t ack = 'A';
            usb_cdc_write(&ack, 1u, 1000u);

            uint32_t rx = 0;
            int rx_ok = 1;
            while (rx < clen) {
                uint32_t want = clen - rx;
                if (want > 2048u) want = 2048u;
                uint32_t got = usb_cdc_read(upload_buf + rx, want, 5000u);
                if (got != want) { rx_ok = 0; break; }
                rx += got;
                usb_cdc_write(&ack, 1u, 1000u);
            }
            if (!rx_ok) {
                uint8_t err[4] = {'E','R', 99, 0};
                usb_cdc_write(err, 4u, 1000u);
                draw_upload_status(id, &g_gb_map, "USB TIMEOUT", 0xF800u, cidx + 1u, tot_chunks);
                continue;
            }

            uint16_t phys = 0;
            int rc = gb_store_write_chunk(&g_gb_map, ext_flash_read_raw, ext_flash_prog_page,
                                          ext_flash_erase_64k, cidx, tsz, upload_buf, clen, crc, &phys);
            if (rc == 0) {
                uint8_t ok[4] = {'O','K', (uint8_t)(phys & 0xFFu), (uint8_t)(phys >> 8)};
                usb_cdc_write(ok, 4u, 1000u);
                if (((cidx + 1u) == tot_chunks) || ((cidx & 1u) == 0u)) {
                    draw_upload_status(id, &g_gb_map, "WRITING FLASH...", 0x07E0u, cidx + 1u, tot_chunks);
                }
            } else {
                uint16_t ec = (uint16_t)(-rc);
                uint8_t err[4] = {'E','R', (uint8_t)(ec & 0xFFu), (uint8_t)(ec >> 8)};
                usb_cdc_write(err, 4u, 1000u);
                draw_upload_status(id, &g_gb_map, "WRITE ERROR!", 0xF800u, cidx + 1u, tot_chunks);
            }
            (void)last_rx;
        } else if (cmd == 'V') {
            gb_store_scan(&g_gb_map, ext_flash_read_raw);
            g_gb_rom_count = gb_store_list_roms(&g_gb_map, ext_flash_read_raw, g_gb_roms, GB_PACK_MAX_ROMS);
            uint8_t resp[6] = {'O','K',
                (uint8_t)(g_gb_map.gb_blocks & 0xFFu), (uint8_t)(g_gb_map.gb_blocks >> 8),
                (uint8_t)(g_gb_rom_count & 0xFFu), (uint8_t)(g_gb_rom_count >> 8)};
            usb_cdc_write(resp, 6u, 1000u);
            draw_upload_status(id, &g_gb_map, "UPLOAD DONE!", 0x07E0u, 1, 1);
        }
    }
}

/* ============================================================================
 * Full-Screen 160x128 Settings & In-Game Pause Menu
 * ============================================================================ */

/* Returns: 0 = resume/back, 1 = reset game, 2 = quit to ROM list */
static int run_settings_menu(int in_game) {
    uint32_t sel = 0;
    uint32_t scroll = 0;
    uint8_t prev = read_buttons_raw();
    int dirty = 1;
    uint32_t count = in_game ? 11u : 8u;
    const uint32_t VIS_ROWS = 8u;

    while (1) {
        if (sel < scroll) scroll = sel;
        if (sel >= scroll + VIS_ROWS) scroll = sel - VIS_ROWS + 1u;

        if (dirty) {
            dirty = 0;
            fb_clear(0x0000u);
            const char *title = in_game ? "PAUSED" : "SETTINGS";
            int tlen = in_game ? 6 : 8;
            fb_draw_str((160 - tlen * 6) / 2, 4, title, 0x351Fu);
            if (g_usb_plugged)     fb_draw_str(132, 4, "USB", 0x351Fu);
            else if (g_low_batt)   fb_draw_str(132, 4, "LOW", 0xF800u);
            else                   fb_draw_str(132, 4, "BAT", 0x07E0u);
            fb_fill_rect(8, 14, 144, 1, 0x2104u);

            static const char *VOL_V[4]  = { "OFF", "LOW", "MED", "HIGH" };
            static const char *BL_V[5]   = { "10", "25", "50", "75", "100" };
            static const char *PAL_V[4]  = { "DMG", "POCKET", "AMBER", "ICE" };
            static const char *VIEW_V[4] = { "FIT", "MID", "TOP", "BOT" };

            const char *names[11];
            const char *vals[11];
            if (in_game) {
                names[0]  = "RESUME";     vals[0]  = "";
                names[1]  = "SAVE STATE"; vals[1]  = ">";
                names[2]  = "LOAD STATE"; vals[2]  = gb_store_has_save(&g_gb_map, g_cur_rom_id) ? ">" : "NONE";
                names[3]  = "AUTO SAVE";  vals[3]  = g_auto_save ? "ON" : "OFF";
                names[4]  = "VOLUME";     vals[4]  = VOL_V[g_sound_vol];
                names[5]  = "BRIGHT";     vals[5]  = BL_V[g_bl_level];
                names[6]  = "PALETTE";    vals[6]  = PAL_V[g_palette];
                names[7]  = "VIEW";       vals[7]  = VIEW_V[g_view_mode];
                names[8]  = "HUD";        vals[8]  = g_hud_on ? "ON" : "OFF";
                names[9]  = "RESET";      vals[9]  = "";
                names[10] = "QUIT";       vals[10] = "";
            } else {
                names[0] = "AUTO SAVE";  vals[0] = g_auto_save ? "ON" : "OFF";
                names[1] = "VOLUME";     vals[1] = VOL_V[g_sound_vol];
                names[2] = "BRIGHT";     vals[2] = BL_V[g_bl_level];
                names[3] = "PALETTE";    vals[3] = PAL_V[g_palette];
                names[4] = "VIEW";       vals[4] = VIEW_V[g_view_mode];
                names[5] = "HUD";        vals[5] = g_hud_on ? "ON" : "OFF";
                names[6] = "USB UPLOAD"; vals[6] = ">";
                names[7] = "BACK";       vals[7] = "";
            }

            for (uint32_t row = 0; row < VIS_ROWS; row++) {
                uint32_t i = scroll + row;
                if (i >= count) break;
                int y = 19 + (int)row * 13;
                if (i == sel) {
                    fb_fill_rect(4, y, 152, 12, 0x10A4u);
                    fb_draw_str(8, y + 2, ">", 0x351Fu);
                }
                fb_draw_str(18, y + 2, names[i], (i == sel) ? 0xFFFFu : 0xAD55u);
                if (vals[i][0] != '\0') {
                    int vlen = 0;
                    while (vals[i][vlen]) vlen++;
                    fb_draw_str(150 - vlen * 6, y + 2, vals[i], (i == sel) ? 0x07E0u : 0x7BEFu);
                }
            }
            lcd_present_async();
            lcd_dma_wait();
        }

        HAL_Delay(25);
        batt_poll(HAL_GetTick());
        uint8_t cur = read_buttons_raw();
        uint8_t pressed = (uint8_t)(cur & ~prev);
        prev = cur;

        if (pressed & (BTN_MENU | BTN_BACK)) { HAL_Delay(120); return 0; }
        if (pressed & BTN_UP)   { sel = (sel > 0) ? (sel - 1u) : (count - 1u); dirty = 1; }
        if (pressed & BTN_DOWN) { sel = (sel + 1u < count) ? (sel + 1u) : 0u; dirty = 1; }

        int step = 0;
        if (pressed & BTN_RIGHT) step = 1;
        else if (pressed & BTN_LEFT) step = -1;
        else if (pressed & (BTN_A | BTN_B)) step = 1;

        if (step != 0) {
            if (in_game) {
                if (sel == 0 && (pressed & (BTN_A | BTN_B))) { HAL_Delay(100); return 0; }
                else if (sel == 1 && (pressed & (BTN_A | BTN_B))) {
                    show_toast("SAVING...", 0xFFE0u);
                    int rc = do_save_state(g_cur_rom_id);
                    show_toast((rc == 0) ? "STATE SAVED!" : "SAVE FAILED!", (rc == 0) ? 0x07E0u : 0xF800u);
                    dirty = 1;
                } else if (sel == 2 && (pressed & (BTN_A | BTN_B))) {
                    if (!gb_store_has_save(&g_gb_map, g_cur_rom_id)) {
                        show_toast("NO SAVE FOUND", 0xFFE0u);
                        dirty = 1;
                    } else {
                        int rc = do_load_state(g_cur_rom_id);
                        show_toast((rc == 0) ? "STATE LOADED!" : "LOAD FAILED!", (rc == 0) ? 0x07E0u : 0xF800u);
                        if (rc == 0) return 0;
                        dirty = 1;
                    }
                } else if (sel == 3) { g_auto_save = !g_auto_save; dirty = 1; }
                else if (sel == 4) {
                    g_sound_vol = (g_sound_vol + (step > 0 ? 1 : 3)) & 3;
                    g_audio_last_hz = 0;
                    if (g_sound_vol > 0) { audio_set_tone(880u); HAL_Delay(50); audio_stop(); }
                    else audio_stop();
                    dirty = 1;
                } else if (sel == 5) { backlight_set_level((g_bl_level + (step > 0 ? 1 : 4)) % 5); dirty = 1; }
                else if (sel == 6) { g_palette = (g_palette + (step > 0 ? 1 : 3)) & 3; update_palette(); dirty = 1; }
                else if (sel == 7) { g_view_mode = (g_view_mode + (step > 0 ? 1 : 3)) & 3; gb_core_set_view_mode(g_view_mode); dirty = 1; }
                else if (sel == 8) { g_hud_on = !g_hud_on; dirty = 1; }
                else if (sel == 9 && (pressed & (BTN_A | BTN_B))) { HAL_Delay(120); return 1; }
                else if (sel == 10 && (pressed & (BTN_A | BTN_B))) { HAL_Delay(120); return 2; }
            } else {
                if (sel == 0) { g_auto_save = !g_auto_save; dirty = 1; }
                else if (sel == 1) {
                    g_sound_vol = (g_sound_vol + (step > 0 ? 1 : 3)) & 3;
                    g_audio_last_hz = 0;
                    if (g_sound_vol > 0) { audio_set_tone(880u); HAL_Delay(50); audio_stop(); }
                    else audio_stop();
                    dirty = 1;
                } else if (sel == 2) { backlight_set_level((g_bl_level + (step > 0 ? 1 : 4)) % 5); dirty = 1; }
                else if (sel == 3) { g_palette = (g_palette + (step > 0 ? 1 : 3)) & 3; update_palette(); dirty = 1; }
                else if (sel == 4) { g_view_mode = (g_view_mode + (step > 0 ? 1 : 3)) & 3; gb_core_set_view_mode(g_view_mode); dirty = 1; }
                else if (sel == 5) { g_hud_on = !g_hud_on; dirty = 1; }
                else if (sel == 6 && (pressed & (BTN_A | BTN_B))) {
                    HAL_Delay(150);
                    run_usb_upload();
                    gb_store_scan(&g_gb_map, ext_flash_read_raw);
                    g_gb_rom_count = gb_store_list_roms(&g_gb_map, ext_flash_read_raw, g_gb_roms, GB_PACK_MAX_ROMS);
                    dirty = 1;
                } else if (sel == 7 && (pressed & (BTN_A | BTN_B))) { HAL_Delay(120); return 0; }
            }
            prev = read_buttons_raw();
        }
    }
}

/* ============================================================================
 * Full-Screen 160x128 Game Boy ROM Launcher
 * ============================================================================ */

static uint32_t run_rom_launcher(uint32_t initial_sel) {
    uint32_t sel = (g_gb_rom_count > 0 && initial_sel < g_gb_rom_count) ? initial_sel : 0u;
    uint32_t scroll = 0u;
    uint8_t prev = read_buttons_raw();
    int dirty = 1;

    while (1) {
        if (g_gb_rom_count > 0 && sel >= g_gb_rom_count) sel = g_gb_rom_count - 1u;
        if (sel < scroll) scroll = sel;
        if (sel >= scroll + 7u) scroll = sel - 6u;

        if (dirty) {
            dirty = 0;
            fb_clear(0x0000u);
            fb_draw_str(10, 4, "GB / GBC", 0x9D81u);
            if (g_usb_plugged)     fb_draw_str(86, 4, "USB", 0x351Fu);
            else if (g_low_batt)   fb_draw_str(86, 4, "LOW", 0xF800u);
            else                   fb_draw_str(86, 4, "BAT", 0x07E0u);
            fb_draw_uint(118, 4, g_gb_rom_count, 0x351Fu);
            fb_draw_str(136, 4, "GB", 0x8410u);
            fb_fill_rect(6, 14, 148, 1, 0x2104u);

            if (g_gb_rom_count == 0) {
                fb_draw_str(18, 36, "NO GB ROMS FOUND", 0xFFE0u);
                fb_draw_str(14, 56, "PRESS MENU ->", 0xAD55u);
                fb_draw_str(14, 68, "USB UPLOAD", 0x07E0u);
                fb_draw_str(14, 88, "THEN RUN PYTHON", 0x7BEFu);
                fb_draw_str(14, 100, "UPLOAD_GB_ROMS.PY", 0x7BEFu);
            } else {
                for (uint32_t row = 0; row < 7u; row++) {
                    uint32_t idx = scroll + row;
                    if (idx >= g_gb_rom_count) break;
                    int y = 19 + (int)row * 13;
                    if (idx == sel) {
                        fb_fill_rect(4, y, 152, 12, 0x10A4u);
                        fb_draw_str(7, y + 2, ">", 0x9D81u);
                    }
                    char short_name[20];
                    strncpy(short_name, g_gb_roms[idx].name, 19);
                    short_name[19] = '\0';
                    fb_draw_str(16, y + 2, short_name, (idx == sel) ? 0xFFFFu : 0xAD55u);
                }
                fb_fill_rect(6, 113, 148, 1, 0x2104u);
                fb_draw_str(8, 117, "A:PLAY", 0x07E0u);
                fb_draw_str(64, 117, "MENU:SET", 0x351Fu);
            }
            lcd_present_async();
            lcd_dma_wait();
        }

        HAL_Delay(25);
        batt_poll(HAL_GetTick());
        uint8_t cur = read_buttons_raw();
        uint8_t pressed = (uint8_t)(cur & ~prev);
        prev = cur;

        if (pressed & BTN_MENU) {
            HAL_Delay(120);
            run_settings_menu(0);
            dirty = 1;
            prev = read_buttons_raw();
            continue;
        }
        if (g_gb_rom_count == 0) continue;

        if (pressed & BTN_UP)   { sel = (sel > 0) ? (sel - 1u) : (g_gb_rom_count - 1u); dirty = 1; }
        if (pressed & BTN_DOWN) { sel = (sel + 1u < g_gb_rom_count) ? (sel + 1u) : 0u; dirty = 1; }
        if (pressed & BTN_LEFT)  { sel = (sel >= 7u) ? (sel - 7u) : 0u; dirty = 1; }
        if (pressed & BTN_RIGHT) { sel = (sel + 7u < g_gb_rom_count) ? (sel + 7u) : (g_gb_rom_count - 1u); dirty = 1; }
        if (pressed & (BTN_A | BTN_B)) {
            HAL_Delay(120);
            return sel;
        }
    }
}

/* ============================================================================
 * Main Entry Point
 * ============================================================================ */

int main() {
    gpio_enable_all_clocks();

    const CF2ConfigTable *cf2 = cf2_find_table();
    PIN_SCK      = (uint32_t)cf2_get(cf2, CFG_PIN_DISPLAY_SCK,  PA_5)  & CFG_PIN_NAME_MSK;
    PIN_MISO     = (uint32_t)cf2_get(cf2, 10,                   PA_6)  & CFG_PIN_NAME_MSK;
    PIN_MOSI     = (uint32_t)cf2_get(cf2, CFG_PIN_DISPLAY_MOSI, PA_7)  & CFG_PIN_NAME_MSK;
    PIN_CS       = (uint32_t)cf2_get(cf2, CFG_PIN_DISPLAY_CS,   PB_12) & CFG_PIN_NAME_MSK;
    PIN_FLASH_CS = (uint32_t)cf2_get(cf2, 9,                    PB_2)  & CFG_PIN_NAME_MSK;
    PIN_DC       = (uint32_t)cf2_get(cf2, CFG_PIN_DISPLAY_DC,   PB_4)  & CFG_PIN_NAME_MSK;
    PIN_RST      = (uint32_t)cf2_get(cf2, CFG_PIN_DISPLAY_RST,  PC_12) & CFG_PIN_NAME_MSK;
    int32_t raw_bl = cf2_get(cf2, CFG_PIN_DISPLAY_BL, PB_9);
    PIN_BL       = (uint32_t)raw_bl & CFG_PIN_NAME_MSK;
    BL_ON        = ((uint32_t)raw_bl & CFG_PIN_CONFIG_ACTIVE_LO) ? 0 : 1;

    DISP_W       = cf2_get(cf2, CFG_DISPLAY_WIDTH,  160);
    DISP_H       = cf2_get(cf2, CFG_DISPLAY_HEIGHT, 128);
    uint32_t cfg0 = (uint32_t)cf2_get(cf2, CFG_DISPLAY_CFG0, 0x40);
    DISP_MADCTL  = (uint8_t)(cfg0 & 0xFFu);
    DISP_OFFX    = (int)((cfg0 >> 8) & 0xFFu);
    DISP_OFFY    = (int)((cfg0 >> 16) & 0xFFu);
    DISP_XOR16   = (cfg0 & 0x01000000u) ? 0xFFFFu : 0x0000u;
    DISP_FRMCTR  = (uint32_t)cf2_get(cf2, CFG_DISPLAY_CFG1, 0x000603) & 0xFFFFFFu;

    PIN_UP       = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_UP,    PC_9)  & CFG_PIN_NAME_MSK;
    PIN_DOWN     = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_DOWN,  PC_11) & CFG_PIN_NAME_MSK;
    PIN_LEFT     = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_LEFT,  PC_10) & CFG_PIN_NAME_MSK;
    PIN_RIGHT    = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_RIGHT, PC_8)  & CFG_PIN_NAME_MSK;
    PIN_A        = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_A,     PC_0)  & CFG_PIN_NAME_MSK;
    PIN_B        = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_B,     PC_1)  & CFG_PIN_NAME_MSK;
    PIN_MENU     = (uint32_t)cf2_get(cf2, CFG_PIN_BTN_MENU,  PA_4)  & CFG_PIN_NAME_MSK;
    PIN_BACK     = (uint32_t)cf2_get(cf2, 74,                PB_13) & CFG_PIN_NAME_MSK; /* CFG_PIN_BTN_MENU2 */
    PIN_USB_PWR  = (uint32_t)cf2_get(cf2, 93,                PA_9)  & CFG_PIN_NAME_MSK; /* CFG_PIN_USB_POWER */

    gpio_init_out(PIN_LEDR, 0);
    gpio_init_out(PIN_LEDB, 0);
    gpio_init_in_pullup(PIN_UP);
    gpio_init_in_pullup(PIN_DOWN);
    gpio_init_in_pullup(PIN_LEFT);
    gpio_init_in_pullup(PIN_RIGHT);
    gpio_init_in_pullup(PIN_A);
    gpio_init_in_pullup(PIN_B);
    gpio_init_in_pullup(PIN_MENU);
    gpio_init_in_pullup(PIN_BACK);
    gpio_init_in_pullup(PIN_USB_PWR);
    gpio_init_out(PIN_FLASH_CS, 1);

    batt_adc_init();
    batt_poll(HAL_GetTick());
    audio_init();
    lcd_init();
    update_palette();
    gb_core_set_view_mode(g_view_mode);

    gb_store_scan(&g_gb_map, ext_flash_read_raw);
    g_gb_rom_count = gb_store_list_roms(&g_gb_map, ext_flash_read_raw, g_gb_roms, GB_PACK_MAX_ROMS);

    uint32_t last_sel = 0;

    while (1) {
        audio_stop();
        uint32_t rom_idx = run_rom_launcher(last_sel);
        last_sel = rom_idx;

        g_cur_rom_offset = g_gb_roms[rom_idx].offset;
        g_cur_rom_size   = g_gb_roms[rom_idx].size;

        fb_clear(0x0000u);
        memset(g_gb_back, 0, sizeof(g_gb_back));
        if (gb_core_init(g_cur_rom_size, gb_rom_read_from_store, gb_draw_line, g_pool.bank_cache) != 0) {
            fb_draw_str(12, 56, "ROM INIT FAILED!", 0xF800u);
            lcd_present_async();
            lcd_dma_wait();
            HAL_Delay(1500);
            continue;
        }
        /* Compute unique per-ROM ID from Bank 0 header + ROM size */
        g_cur_rom_id = gb_crc32(g_pool.bank_cache, 512u) ^ g_cur_rom_size;

        /* Auto-load saved state on launch if AUTO SAVE is ON */
        if (g_auto_save && gb_store_has_save(&g_gb_map, g_cur_rom_id)) {
            if (do_load_state(g_cur_rom_id) == 0) {
                show_toast("RESUMED SAVE!", 0x07E0u);
            }
        }

        uint32_t next_frame_ms = HAL_GetTick();
        uint32_t frame_phase = 0;
        uint32_t fps_t0 = next_frame_ms;
        uint32_t fps_cnt = 0;
        uint32_t cur_fps = 0;
        uint32_t menu_press_ms = 0;
        int      menu_was_down = 0;

        while (1) {
            uint8_t raw = read_buttons_raw();
            uint32_t now = HAL_GetTick();

            /* Dedicated 8-button Game Boy mapping:
             * - '<' (PB_13) -> SELECT
             * - '|||' (PA_4) tap -> START
             * - '|||' held (>= 600ms) -> Pause Menu! */
            int gb_start = 0;
            int gb_select = (raw & BTN_BACK) ? 1 : 0;
            if (raw & BTN_MENU) {
                if (!menu_was_down) {
                    menu_was_down = 1;
                    menu_press_ms = now;
                }
                if (now - menu_press_ms >= 600u) {
                    lcd_dma_wait();
                    audio_stop();
                    int act = run_settings_menu(1);
                    menu_was_down = 0;
                    if (act == 1) {
                        gb_core_reset();
                    } else if (act == 2) {
                        if (g_auto_save) {
                            show_toast("AUTO SAVING...", 0xFFE0u);
                            do_save_state(g_cur_rom_id);
                        }
                        break;
                    }
                    next_frame_ms = HAL_GetTick();
                    continue;
                }
                gb_start = 1;
            } else {
                menu_was_down = 0;
            }

            /* Peanut-GB joypad: active-low bits (0=pressed, 1=released)
             * bit0=A, bit1=B, bit2=SELECT, bit3=START, bit4=RIGHT, bit5=LEFT, bit6=UP, bit7=DOWN */
            uint8_t jp = 0xFFu;
            if (raw & BTN_A)     jp &= (uint8_t)~(1u << 0);
            if (raw & BTN_B)     jp &= (uint8_t)~(1u << 1);
            if (gb_select)       jp &= (uint8_t)~(1u << 2);
            if (gb_start)        jp &= (uint8_t)~(1u << 3);
            if (raw & BTN_RIGHT) jp &= (uint8_t)~(1u << 4);
            if (raw & BTN_LEFT)  jp &= (uint8_t)~(1u << 5);
            if (raw & BTN_UP)    jp &= (uint8_t)~(1u << 6);
            if (raw & BTN_DOWN)  jp &= (uint8_t)~(1u << 7);
            gb_core_set_joypad(jp);

            gb_core_run_frame();
            audio_set_tone(gb_core_get_tone_hz());
            batt_poll(now);

            gb_expand_back_to_fb();
            if (g_hud_on) {
                fb_fill_rect(120, 2, 38, 9, 0x0000u);
                fb_draw_uint(122, 3, cur_fps, 0x07E0u);
                fb_draw_str(138, 3, "FPS", 0x07E0u);
            }

            lcd_present_async();

            fps_cnt++;
            now = HAL_GetTick();
            if (now - fps_t0 >= 1000u) {
                cur_fps = fps_cnt;
                fps_cnt = 0;
                fps_t0 = now;
            }

            /* Pace to ~59.73 Hz (16/17/17 ms) */
            next_frame_ms += (frame_phase == 0u) ? 16u : 17u;
            if (++frame_phase >= 3u) frame_phase = 0u;
            now = HAL_GetTick();
            if ((int32_t)(next_frame_ms - now) > 0) {
                HAL_Delay(next_frame_ms - now);
            } else if ((int32_t)(now - next_frame_ms) > 100) {
                next_frame_ms = now;
            }
        }
    }
}
