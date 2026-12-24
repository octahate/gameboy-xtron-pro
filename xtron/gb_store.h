#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* ============================================================================
 * 100% Safe Ovobot-FTL-Respecting Game Boy ROM Pack Storage (W25Q128 16 MB)
 *
 * Rules guaranteed by this module:
 *  1. NEVER touches STM32 internal flash or bootloader.
 *  2. NEVER touches any Xtron Pro MakeCode/Arcade game block OR Arduboy FX
 *     ("ABFXCART") block — both stay 100% intact!
 *  3. Tags Game Boy blocks with Ovobot FTL status byte 0x6B and magic
 *     "GBROMS01" in page 1, with 253 * 256 = 64,768 bytes payload in pages 2..254.
 *  4. Always preserves >= 6 free blocks (384 KB) for Xtron wear-leveling.
 *  5. Supports safely clearing ONLY previous "GBROMS01" blocks when updating
 *     your Game Boy ROM collection.
 * ============================================================================ */

#define GB_STORE_MAGIC_FTL    0x3576348Eu
#define GB_STORE_VALID_FTL    0x4601C6DCu
#define GB_STORE_TAG          0x6Bu
#define GB_SAVE_TAG           0x6Cu
#define GB_STORE_CHUNK_MAX    (253u * 256u) /* 64,768 bytes payload per 64 KB block */
#define GB_STORE_MAX_CHUNKS   220u          /* Up to ~14.2 MB */
#define GB_STORE_RESERVE_FREE 6u            /* Always leave >= 6 free blocks for Xtron */
#define GB_PACK_MAX_ROMS      63u
#define GB_MAX_SAVE_SLOTS     32u

typedef struct {
    char     magic[8];     /* "GBSAVE01" */
    uint32_t rom_id;       /* CRC32 of ROM header + size */
    uint32_t state_len;
    uint32_t crc32;
} __attribute__((packed)) GbSaveHeader;

typedef void (*GbFlashReadFn)(uint32_t addr, uint8_t *buf, uint32_t len);
typedef int  (*GbFlashProgFn)(uint32_t addr, const uint8_t *buf, uint32_t len);
typedef int  (*GbFlashErase64kFn)(uint32_t addr);

typedef struct {
    char     magic[8];     /* "GBROMS01" */
    uint32_t chunk_idx;
    uint32_t total_size;
    uint32_t chunk_len;
    uint32_t crc32;
} __attribute__((packed)) GbChunkHeader;

typedef struct {
    char     name[32];     /* Null-terminated display name */
    uint32_t offset;       /* Byte offset in virtual GBPACK01 image */
    uint32_t size;         /* ROM size in bytes */
    uint8_t  reserved[24];
} __attribute__((packed)) GbRomEntry;

typedef struct {
    uint16_t valid_ftl_blocks;
    uint16_t free_blocks;
    uint16_t gb_blocks;
    uint16_t save_blocks;
    uint16_t other_blocks;       /* Xtron apps + Arduboy FX (NEVER TOUCHED!) */
    uint16_t spare_blocks;
    uint16_t reclaimable_blocks; /* Blocks with 0 live pages (only 0xFF/0x00) */
    uint32_t gb_total_size;
    uint16_t chunk_to_phys[GB_STORE_MAX_CHUNKS]; /* 0xFFFF = missing */
    uint8_t  free_list[256];
    uint8_t  reclaim_list[256];
    uint8_t  gb_phys_list[256];
    uint32_t save_rom_id[GB_MAX_SAVE_SLOTS];
    uint8_t  save_phys[GB_MAX_SAVE_SLOTS];
} GbStoreMap;

static uint32_t gb_crc32(const uint8_t *data, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
        }
    }
    return ~crc;
}

static inline uint32_t gb_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint16_t gb_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void gb_store_scan(GbStoreMap *m, GbFlashReadFn read_fn) {
    memset(m, 0, sizeof(*m));
    for (uint32_t i = 0; i < GB_STORE_MAX_CHUNKS; i++) m->chunk_to_phys[i] = 0xFFFFu;

    uint8_t hdr[20];
    uint8_t stat[256];
    GbChunkHeader ch;

    for (uint32_t p = 0; p < 256u; p++) {
        uint32_t base = p << 16;
        read_fn(base, hdr, 20u);
        uint32_t magic = gb_le32(hdr + 0);
        uint16_t lbid  = gb_le16(hdr + 6);
        uint32_t vmag  = gb_le32(hdr + 16);

        if (magic != GB_STORE_MAGIC_FTL) continue;
        m->valid_ftl_blocks++;

        if (lbid == 0xFFFFu || vmag != GB_STORE_VALID_FTL) {
            m->spare_blocks++;
            continue;
        }

        read_fn(base + 0xFF00u, stat, 256u);

        int all_free = 1;
        int all_gb_tag = 1;
        int all_save_tag = 1;
        int has_live = 0;
        for (int pg = 1; pg <= 254; pg++) {
            uint8_t s = stat[pg];
            if (s == 0xFFu) {
                /* free page */
            } else if (s == 0x00u) {
                all_free = 0;
            } else {
                all_free = 0;
                has_live = 1;
            }
            if (s != GB_STORE_TAG) all_gb_tag = 0;
            if (s != GB_SAVE_TAG)  all_save_tag = 0;
        }

        if (all_free) {
            m->free_list[m->free_blocks++] = (uint8_t)p;
        } else if (all_gb_tag) {
            read_fn(base + 256u, (uint8_t *)&ch, sizeof(ch));
            if (memcmp(ch.magic, "GBROMS01", 8) == 0 && ch.chunk_idx < GB_STORE_MAX_CHUNKS) {
                m->chunk_to_phys[ch.chunk_idx] = (uint16_t)p;
                m->gb_total_size = ch.total_size;
                m->gb_phys_list[m->gb_blocks++] = (uint8_t)p;
            } else {
                m->other_blocks++;
            }
        } else if (all_save_tag) {
            GbSaveHeader sh;
            read_fn(base + 256u, (uint8_t *)&sh, sizeof(sh));
            if (memcmp(sh.magic, "GBSAVE01", 8) == 0 && m->save_blocks < GB_MAX_SAVE_SLOTS) {
                m->save_rom_id[m->save_blocks] = sh.rom_id;
                m->save_phys[m->save_blocks]   = (uint8_t)p;
                m->save_blocks++;
            } else {
                m->other_blocks++;
            }
        } else if (!has_live) {
            m->reclaim_list[m->reclaimable_blocks++] = (uint8_t)p;
        } else {
            m->other_blocks++;
        }
    }
}

static uint32_t gb_store_read(const GbStoreMap *m, GbFlashReadFn read_fn, uint32_t offset, uint8_t *dst, uint32_t len) {
    if (offset >= m->gb_total_size) return 0;
    if (offset + len > m->gb_total_size) len = m->gb_total_size - offset;
    uint32_t done = 0;
    while (done < len) {
        uint32_t pos = offset + done;
        uint32_t ci = pos / GB_STORE_CHUNK_MAX;
        uint32_t co = pos % GB_STORE_CHUNK_MAX;
        if (ci >= GB_STORE_MAX_CHUNKS || m->chunk_to_phys[ci] == 0xFFFFu) break;
        uint32_t take = GB_STORE_CHUNK_MAX - co;
        if (take > len - done) take = len - done;
        uint32_t phys = ((uint32_t)m->chunk_to_phys[ci] << 16) + 512u + co;
        read_fn(phys, dst + done, take);
        done += take;
    }
    return done;
}

/* Safely erase ONLY existing "GBROMS01" blocks (preserving Ovobot FTL header + erase count) */
static int gb_store_clear_gb_blocks(
    GbStoreMap *m,
    GbFlashReadFn read_fn,
    GbFlashProgFn prog_fn,
    GbFlashErase64kFn erase_fn
) {
    uint8_t hdr[20], verify[20];
    GbChunkHeader ch;
    for (uint32_t i = 0; i < m->gb_blocks; i++) {
        uint32_t base = (uint32_t)m->gb_phys_list[i] << 16;
        read_fn(base, hdr, 20u);
        if (gb_le32(hdr) != GB_STORE_MAGIC_FTL || gb_le32(hdr + 16) != GB_STORE_VALID_FTL) continue;
        read_fn(base + 256u, (uint8_t *)&ch, sizeof(ch));
        if (memcmp(ch.magic, "GBROMS01", 8) != 0) continue; /* Extra safety check */

        uint32_t ec = gb_le32(hdr + 8) + 1u;
        hdr[8]  = (uint8_t)(ec & 0xFFu);
        hdr[9]  = (uint8_t)((ec >> 8) & 0xFFu);
        hdr[10] = (uint8_t)((ec >> 16) & 0xFFu);
        hdr[11] = (uint8_t)((ec >> 24) & 0xFFu);

        if (erase_fn(base) != 0) return -1;
        if (prog_fn(base, hdr, 20u) != 0) return -2;
        read_fn(base, verify, 20u);
        if (memcmp(hdr, verify, 20u) != 0) return -3;
    }
    gb_store_scan(m, read_fn);
    return 0;
}

static int gb_store_write_chunk(
    GbStoreMap *m,
    GbFlashReadFn read_fn,
    GbFlashProgFn prog_fn,
    GbFlashErase64kFn erase_fn,
    uint32_t chunk_idx,
    uint32_t total_size,
    const uint8_t *payload,
    uint32_t chunk_len,
    uint32_t expected_crc,
    uint16_t *out_phys_block
) {
    if (chunk_idx >= GB_STORE_MAX_CHUNKS || chunk_len == 0 || chunk_len > GB_STORE_CHUNK_MAX) return -1;
    if (gb_crc32(payload, chunk_len) != expected_crc) return -2;

    if (m->chunk_to_phys[chunk_idx] != 0xFFFFu) {
        GbChunkHeader existing;
        read_fn(((uint32_t)m->chunk_to_phys[chunk_idx] << 16) + 256u, (uint8_t *)&existing, sizeof(existing));
        if (memcmp(existing.magic, "GBROMS01", 8) == 0 &&
            existing.chunk_idx == chunk_idx &&
            existing.chunk_len == chunk_len &&
            existing.crc32 == expected_crc) {
            if (out_phys_block) *out_phys_block = m->chunk_to_phys[chunk_idx];
            return 0;
        }
        return -3;
    }

    uint32_t total_avail = (uint32_t)m->free_blocks + (uint32_t)m->reclaimable_blocks;
    if (total_avail <= GB_STORE_RESERVE_FREE) return -4;

    int needs_erase = 0;
    uint8_t phys;
    if (m->free_blocks > 0) {
        phys = m->free_list[--m->free_blocks];
    } else {
        phys = m->reclaim_list[--m->reclaimable_blocks];
        needs_erase = 1;
    }
    uint32_t base = (uint32_t)phys << 16;

    uint8_t hdr[20], stat[256];
    read_fn(base, hdr, 20u);
    if (gb_le32(hdr) != GB_STORE_MAGIC_FTL || gb_le32(hdr + 16) != GB_STORE_VALID_FTL) return -5;
    if (gb_le16(hdr + 6) == 0xFFFFu) return -5;
    read_fn(base + 0xFF00u, stat, 256u);
    for (int pg = 1; pg <= 254; pg++) {
        if (needs_erase) {
            if (stat[pg] != 0xFFu && stat[pg] != 0x00u) return -6;
        } else {
            if (stat[pg] != 0xFFu) return -6;
        }
    }

    uint8_t page_buf[256], verify_buf[256];
    if (needs_erase) {
        if (!erase_fn) return -13;
        uint32_t ec = gb_le32(hdr + 8) + 1u;
        hdr[8]  = (uint8_t)(ec & 0xFFu);
        hdr[9]  = (uint8_t)((ec >> 8) & 0xFFu);
        hdr[10] = (uint8_t)((ec >> 16) & 0xFFu);
        hdr[11] = (uint8_t)((ec >> 24) & 0xFFu);
        if (erase_fn(base) != 0) return -14;
        if (prog_fn(base, hdr, 20u) != 0) return -15;
        read_fn(base, verify_buf, 20u);
        if (memcmp(hdr, verify_buf, 20u) != 0) return -16;
        memset(stat, 0xFF, sizeof(stat));
    }

    memset(page_buf, 0xFF, sizeof(page_buf));
    GbChunkHeader *ch = (GbChunkHeader *)page_buf;
    memcpy(ch->magic, "GBROMS01", 8);
    ch->chunk_idx = chunk_idx;
    ch->total_size = total_size;
    ch->chunk_len = chunk_len;
    ch->crc32 = expected_crc;

    if (prog_fn(base + 256u, page_buf, 256u) != 0) return -7;
    read_fn(base + 256u, verify_buf, 256u);
    if (memcmp(page_buf, verify_buf, 256u) != 0) return -8;

    uint32_t written = 0;
    for (uint32_t pg = 2u; pg <= 254u && written < chunk_len; pg++) {
        uint32_t take = chunk_len - written;
        if (take > 256u) take = 256u;
        memset(page_buf, 0xFF, sizeof(page_buf));
        memcpy(page_buf, payload + written, take);
        if (prog_fn(base + pg * 256u, page_buf, 256u) != 0) return -9;
        read_fn(base + pg * 256u, verify_buf, 256u);
        if (memcmp(page_buf, verify_buf, 256u) != 0) return -10;
        written += take;
    }

    /* Tag pages 1..254 with 0x6B in status page (+0xFF00) */
    for (int pg = 1; pg <= 254; pg++) stat[pg] = GB_STORE_TAG;
    if (prog_fn(base + 0xFF00u, stat, 256u) != 0) return -11;
    read_fn(base + 0xFF00u, verify_buf, 256u);
    if (memcmp(stat, verify_buf, 256u) != 0) return -12;

    m->chunk_to_phys[chunk_idx] = phys;
    m->gb_total_size = total_size;
    m->gb_phys_list[m->gb_blocks++] = phys;
    if (out_phys_block) *out_phys_block = phys;
    return 0;
}

/* Parse GBPACK01 header from stored GBROMS01 pack */
static uint32_t gb_store_list_roms(const GbStoreMap *m, GbFlashReadFn read_fn, GbRomEntry *out, uint32_t max_roms) {
    if (m->gb_blocks == 0 || m->gb_total_size < 4096u) return 0;
    uint8_t hdr[16];
    if (gb_store_read(m, read_fn, 0u, hdr, 16u) != 16u) return 0;
    if (memcmp(hdr, "GBPACK01", 8) != 0) return 0;
    uint32_t n = gb_le32(hdr + 8);
    if (n > GB_PACK_MAX_ROMS) n = GB_PACK_MAX_ROMS;
    if (n > max_roms) n = max_roms;
    for (uint32_t i = 0; i < n; i++) {
        gb_store_read(m, read_fn, 16u + i * 64u, (uint8_t *)&out[i], sizeof(GbRomEntry));
        out[i].name[31] = '\0';
    }
    return n;
}

/* Save a per-ROM state blob (up to 64,768 bytes) into 1 dedicated 64 KB GBSAVE01 block.
 * Overwrites the ROM's existing GBSAVE01 block if present, otherwise allocates 1 free block. */
static int gb_store_save_state(
    GbStoreMap *m,
    GbFlashReadFn read_fn,
    GbFlashProgFn prog_fn,
    GbFlashErase64kFn erase_fn,
    uint32_t rom_id,
    const uint8_t *payload,
    uint32_t state_len
) {
    if (state_len == 0 || state_len > GB_STORE_CHUNK_MAX) return -1;
    uint32_t crc = gb_crc32(payload, state_len);

    int existing_idx = -1;
    for (uint32_t i = 0; i < m->save_blocks; i++) {
        if (m->save_rom_id[i] == rom_id) { existing_idx = (int)i; break; }
    }

    int needs_erase = 0;
    uint8_t phys = 0;
    if (existing_idx >= 0) {
        phys = m->save_phys[existing_idx];
        needs_erase = 1;
    } else {
        if (m->save_blocks >= GB_MAX_SAVE_SLOTS) return -2;
        uint32_t total_avail = (uint32_t)m->free_blocks + (uint32_t)m->reclaimable_blocks;
        if (total_avail <= GB_STORE_RESERVE_FREE) return -3;
        if (m->free_blocks > 0) {
            phys = m->free_list[--m->free_blocks];
        } else {
            phys = m->reclaim_list[--m->reclaimable_blocks];
            needs_erase = 1;
        }
    }

    uint32_t base = (uint32_t)phys << 16;
    uint8_t hdr[20], stat[256], page_buf[256], verify_buf[256];
    read_fn(base, hdr, 20u);
    if (gb_le32(hdr) != GB_STORE_MAGIC_FTL || gb_le32(hdr + 16) != GB_STORE_VALID_FTL) return -4;
    read_fn(base + 0xFF00u, stat, 256u);

    if (needs_erase) {
        if (existing_idx >= 0) {
            GbSaveHeader old_sh;
            read_fn(base + 256u, (uint8_t *)&old_sh, sizeof(old_sh));
            if (memcmp(old_sh.magic, "GBSAVE01", 8) != 0) return -5;
        }
        uint32_t ec = gb_le32(hdr + 8) + 1u;
        hdr[8]  = (uint8_t)(ec & 0xFFu);
        hdr[9]  = (uint8_t)((ec >> 8) & 0xFFu);
        hdr[10] = (uint8_t)((ec >> 16) & 0xFFu);
        hdr[11] = (uint8_t)((ec >> 24) & 0xFFu);
        if (erase_fn(base) != 0) return -6;
        if (prog_fn(base, hdr, 20u) != 0) return -7;
        read_fn(base, verify_buf, 20u);
        if (memcmp(hdr, verify_buf, 20u) != 0) return -8;
        memset(stat, 0xFF, sizeof(stat));
    }

    memset(page_buf, 0xFF, sizeof(page_buf));
    GbSaveHeader *sh = (GbSaveHeader *)page_buf;
    memcpy(sh->magic, "GBSAVE01", 8);
    sh->rom_id = rom_id;
    sh->state_len = state_len;
    sh->crc32 = crc;
    if (prog_fn(base + 256u, page_buf, 256u) != 0) return -9;

    uint32_t written = 0;
    for (uint32_t pg = 2u; pg <= 254u && written < state_len; pg++) {
        uint32_t take = state_len - written;
        if (take > 256u) take = 256u;
        memset(page_buf, 0xFF, sizeof(page_buf));
        memcpy(page_buf, payload + written, take);
        if (prog_fn(base + pg * 256u, page_buf, 256u) != 0) return -10;
        written += take;
    }

    for (int pg = 1; pg <= 254; pg++) stat[pg] = GB_SAVE_TAG;
    if (prog_fn(base + 0xFF00u, stat, 256u) != 0) return -11;

    if (existing_idx < 0) {
        m->save_rom_id[m->save_blocks] = rom_id;
        m->save_phys[m->save_blocks]   = phys;
        m->save_blocks++;
    }
    return 0;
}

static int gb_store_has_save(const GbStoreMap *m, uint32_t rom_id) {
    for (uint32_t i = 0; i < m->save_blocks; i++) {
        if (m->save_rom_id[i] == rom_id) return 1;
    }
    return 0;
}

static int gb_store_load_state(
    const GbStoreMap *m,
    GbFlashReadFn read_fn,
    uint32_t rom_id,
    uint8_t *dst,
    uint32_t max_len,
    uint32_t *out_len
) {
    int idx = -1;
    for (uint32_t i = 0; i < m->save_blocks; i++) {
        if (m->save_rom_id[i] == rom_id) { idx = (int)i; break; }
    }
    if (idx < 0) return -1;

    uint32_t base = (uint32_t)m->save_phys[idx] << 16;
    GbSaveHeader sh;
    read_fn(base + 256u, (uint8_t *)&sh, sizeof(sh));
    if (memcmp(sh.magic, "GBSAVE01", 8) != 0 || sh.rom_id != rom_id) return -2;
    if (sh.state_len == 0 || sh.state_len > max_len || sh.state_len > GB_STORE_CHUNK_MAX) return -3;

    read_fn(base + 512u, dst, sh.state_len);
    if (gb_crc32(dst, sh.state_len) != sh.crc32) return -4;
    if (out_len) *out_len = sh.state_len;
    return 0;
}
