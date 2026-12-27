#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "../runtime/gb_core.h"

static uint8_t *g_rom_buf = NULL;
static uint32_t g_rom_len = 0;
static uint8_t  g_bank_cache[128 * 1024];

static char g_serial_out[8192];
static size_t g_serial_pos = 0;

static uint32_t host_read_rom(uint32_t offset, uint8_t *dst, uint32_t len) {
    if (offset >= g_rom_len) return 0;
    if (offset + len > g_rom_len) len = g_rom_len - offset;
    memcpy(dst, g_rom_buf + offset, len);
    return len;
}

static void host_draw_line(const uint8_t *pixels, uint8_t line) {
    (void)pixels; (void)line;
}

static void host_serial_tx(uint8_t byte) {
    if (g_serial_pos + 1 < sizeof(g_serial_out)) {
        g_serial_out[g_serial_pos++] = (char)byte;
        g_serial_out[g_serial_pos] = '\0';
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <rom.gb> [max_frames]\n", argv[0]);
        return 2;
    }
    int max_frames = (argc >= 3) ? atoi(argv[2]) : 3600;

    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    g_rom_buf = (uint8_t *)malloc((size_t)sz);
    g_rom_len = (uint32_t)fread(g_rom_buf, 1, (size_t)sz, f);
    fclose(f);

    g_serial_pos = 0;
    g_serial_out[0] = '\0';

    int rc = gb_core_init(g_rom_len, host_read_rom, host_draw_line, g_bank_cache);
    if (rc != 0) {
        printf("INIT FAILED (%d): %s\n", rc, argv[1]);
        return 1;
    }
    gb_core_set_serial_cb(host_serial_tx);

    int passed = 0, failed = 0;
    for (int fr = 0; fr < max_frames; fr++) {
        gb_core_run_frame();
        if (strstr(g_serial_out, "Passed")) { passed = 1; break; }
        if (strstr(g_serial_out, "Failed")) { failed = 1; break; }
        /* Some Blargg ROMs write status at Cart RAM 0xA000..0xA004 (0x80=running, 0=pass) */
        const uint8_t *cram = gb_core_get_cart_ram();
        if (cram[1] == 0xDE && cram[2] == 0xB0 && cram[3] == 0x61 && cram[0] != 0x80) {
            if (g_serial_pos == 0) {
                strncpy(g_serial_out, (const char *)(cram + 4), sizeof(g_serial_out) - 1);
            }
            if (cram[0] == 0) passed = 1; else failed = 1;
            break;
        }
    }

    printf("=== %s ===\n%s\nResult: %s\n\n",
           argv[1],
           g_serial_out[0] ? g_serial_out : "(no serial/ram text)",
           passed ? "PASSED" : (failed ? "FAILED" : "TIMEOUT"));
    free(g_rom_buf);
    return passed ? 0 : 1;
}
