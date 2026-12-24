# Game Boy (DMG) Emulator for Ovobot Xtron Pro

Native **Game Boy (DMG)** emulator for the **Ovobot Xtron Pro** (STM32F412RE @ 84 MHz, 256 KB SRAM, 16 MB external W25Q128 SPI flash) running at **~55–60 FPS** with persistent per-ROM save states, auto-save/resume, async DMA2 LCD blitting, 4 classic palettes, PWM audio, and a safe non-destructive USB ROM uploader.

## Highlights

- **Full-Speed Peanut-GB Core (`runtime/gb_core.c`, `runtime/peanut_gb.h`):**
  - Optimized for STM32F4 Cortex-M4: inlined `__gb_step_cpu`, inlined ROM0/ROMN/WRAM/HRAM fast paths, off-screen scanline PPU skip, MBC1/2/3/5 support, 32 KB Cart RAM, and a **128 KB SRAM ROM bank cache** (Bank 0 permanently pinned + 7×16 KB cached banks).
- **Parallel 5 KB Backbuffer + Async DMA2 LCD (`160×128`):**
  - Exact **1:1 horizontal fit** (`160 = 160`) with 4 crisp vertical modes: `FIT` (exact 9:8, zero blur), `MID`, `TOP`, and `BOT` (1:1 pixel-perfect crop).
  - 4 palettes: `DMG` (classic green), `POCKET` (grayscale), `AMBER`, and `ICE`.
- **Persistent Per-ROM Save States + Auto-Save:**
  - Manual **`SAVE STATE`** / **`LOAD STATE`** in the in-game Pause Menu.
  - **`AUTO SAVE: ON`** by default — automatically saves your exact state when you quit a game and resumes right where you left off when you launch it again.
  - Stored in dedicated `GBSAVE01` blocks on W25Q128 (CRC32-verified, survives power-off and ROM re-uploads).
- **100% Safe Multi-ROM Storage (`xtron/gb_store.h` + `tools/upload_gb_roms.py`):**
  - Stores up to **63 `.gb` ROMs** in unused 64 KB blocks (`GBROMS01`) without touching your Xtron Pro MakeCode/Arcade games **or** your Arduboy FX cart (`ABFXCART`).
- **Audio & Hardware Polish:**
  - Ch1/Ch2 melody synth on 4 MHz narrow-pulse PWM audio (`OFF` / `LOW` / `MED` / `HIGH`), 5-level PWM screen brightness (`10`–`100%`), front LEDs off during gameplay.

## Quick Install (Pre-Built)

1. **Flash the firmware:**
   - Put your Xtron Pro in bootloader mode and copy **`release/gameboy_xtron.uf2`** onto the USB drive.
2. **Upload `.gb` ROMs (2 open-source homebrew games are included in `roms/`):**
   - On the Xtron Pro, press **`|||`** (`MENU`) → **`USB UPLOAD`**.
   - Run the zero-dependency Python uploader:
     ```bash
     # Optional read-only check:
     python3 tools/upload_gb_roms.py --dry-run

     # Upload all *.gb files in roms/ (or pass specific .gb files):
     python3 tools/upload_gb_roms.py
     ```
     *(On Linux, prefix with `sudo` if `/dev/ttyACM0` requires root.)*
   - Press **`|||`** (`MENU`) to return to the launcher and play!

## Controls

- **Launcher:** `UP` / `DOWN` browse · `LEFT` / `RIGHT` page jump · `A` / `B` launch · `|||` opens Settings
- **In-Game:**
  - `D-Pad`, `A`, `B` → direct 1:1 Game Boy controls
  - **`<`** (`PB_13`) → dedicated **`SELECT`**
  - Tap **`|||`** (`PA_4`) → **`START`**
  - Hold **`|||`** (0.6 s) → **Pause Menu** (`RESUME`, `SAVE STATE`, `LOAD STATE`, `AUTO SAVE`, `VOLUME`, `BRIGHT`, `PALETTE`, `VIEW`, `HUD`, `RESET`, `QUIT`)
- **Battery Indicator:** Menu header shows `USB` / `BAT` / `LOW`, and the Red LED pulses gently when battery drops to low voltage (`VREFINT` monitor).

## Included Open-Source Homebrew ROMs (`roms/`)

- `2048.gb` (32 KB) — Classic 2048 puzzle game (`Sanqui/2048-gb`)
- `Tobu_Tobu_Girl.gb` (256 KB) — Arcade platformer (`SimonLarsen/tobutobugirl`)

## Building from Source

Requires the Arm GNU Toolchain (`arm-none-eabi-gcc` with `newlib`), `cmake`, `ninja`, and `python3`:

```bash
./build_xtron.sh
```
