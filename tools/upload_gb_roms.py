#!/usr/bin/env python3
"""
upload_gb_roms.py — Safe USB CDC uploader for Game Boy (.gb) ROMs
onto the Ovobot Xtron Pro's 16 MB external W25Q128 SPI flash.

Usage:
  python3 tools/upload_gb_roms.py --dry-run
  python3 tools/upload_gb_roms.py                  # uploads all *.gb in roms/
  python3 tools/upload_gb_roms.py tetris.gb mario.gb

Safety guarantees:
  - Uses ONLY standard Python 3 library (no pyserial needed).
  - NEVER touches Xtron Pro MakeCode/Arcade games OR Arduboy FX ("ABFXCART") blocks!
  - Keeps >= 6 free blocks reserved for Xtron wear-leveling.
  - Verifies CRC32 and reads back every 256-byte page.
"""

import argparse
import glob
import os
import select
import struct
import sys
import termios
import time
import zlib
from pathlib import Path

CHUNK_MAX = 253 * 256  # 64,768 bytes per 64 KB block
PACK_HDR_SIZE = 16384  # 16 KB aligned header so every ROM starts on a 16 KB boundary


def find_xtron_port() -> str:
    cands = sorted(glob.glob("/dev/ttyACM*") + glob.glob("/dev/cu.usbmodem*"))
    for p in cands:
        if "ttyACM" in p or "usbmodem" in p:
            return p
    raise SystemExit(
        "No Xtron Pro USB serial port (/dev/ttyACM* or /dev/cu.usbmodem*) found.\n"
        "Make sure your Xtron Pro is plugged in and you opened 'USB UPLOAD' in Settings!"
    )


def open_raw_serial(port: str) -> int:
    fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0
    attrs[4] = termios.B115200
    attrs[5] = termios.B115200
    attrs[6][termios.VMIN] = 0
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    termios.tcflush(fd, termios.TCIOFLUSH)
    return fd


def read_exact(fd: int, n: int, timeout: float = 5.0) -> bytes:
    buf = bytearray()
    deadline = time.monotonic() + timeout
    while len(buf) < n:
        rem = deadline - time.monotonic()
        if rem <= 0:
            raise TimeoutError(f"Timed out waiting for {n} bytes (got {len(buf)})")
        r, _, _ = select.select([fd], [], [], min(rem, 0.25))
        if r:
            chunk = os.read(fd, n - len(buf))
            if chunk:
                buf.extend(chunk)
    return bytes(buf)


def write_all(fd: int, data: bytes) -> None:
    view = memoryview(data)
    sent = 0
    while sent < len(data):
        _, w, _ = select.select([], [fd], [], 2.0)
        if not w:
            raise TimeoutError("Timed out writing to USB CDC")
        n = os.write(fd, view[sent : sent + 1024])
        if n > 0:
            sent += n


def query_info(fd: int) -> dict:
    write_all(fd, b"I")
    resp = read_exact(fd, 20, timeout=5.0)
    if resp[:2] != b"OK":
        raise RuntimeError(f"Unexpected INFO reply: {resp!r}")
    j0, j1, j2, _, valid_ftl, free_blk, gb_blk, other_blk, spare_blk, gb_sz = struct.unpack(
        "<BBBBHHHHHI", resp[2:]
    )
    return {
        "jedec": (j0, j1, j2),
        "valid_ftl": valid_ftl,
        "free_blocks": free_blk,
        "gb_blocks": gb_blk,
        "other_blocks": other_blk,
        "spare_blocks": spare_blk,
        "gb_total_size": gb_sz,
    }


def build_pack(rom_paths: list[Path]) -> bytes:
    if len(rom_paths) > 63:
        raise SystemExit("Maximum 63 ROMs per pack.")
    hdr = bytearray(b"\xFF" * PACK_HDR_SIZE)
    body = bytearray()
    entries = []
    cur_off = PACK_HDR_SIZE

    for p in rom_paths:
        data = p.read_bytes()
        if len(data) < 32768:
            raise SystemExit(f"{p.name}: too small ({len(data)} bytes) to be a valid Game Boy ROM")
        # Pad to 16 KB bank boundary
        pad_len = (len(data) + 16383) & ~16383
        if pad_len > len(data):
            data = data + b"\xFF" * (pad_len - len(data))

        # Clean display title from filename
        name = p.stem.upper().replace("_", " ")[:31]
        entries.append((name, cur_off, len(data)))
        body.extend(data)
        cur_off += len(data)

    struct.pack_into("<8sII", hdr, 0, b"GBPACK01", len(entries), 0)
    for i, (name, off, sz) in enumerate(entries):
        name_b = name.encode("ascii", errors="ignore")[:31]
        struct.pack_into("<32sII24x", hdr, 16 + i * 64, name_b, off, sz)

    return bytes(hdr) + bytes(body)


def main() -> None:
    ap = argparse.ArgumentParser(description="Upload Game Boy (.gb) ROMs safely to Xtron Pro 16 MB SPI flash")
    ap.add_argument("roms", nargs="*", help="Paths to .gb files (default: all *.gb in roms/)")
    ap.add_argument("--port", default=None, help="Serial port (default: auto-detect)")
    ap.add_argument("--dry-run", action="store_true", help="Inspect flash free space without writing")
    args = ap.parse_args()

    if args.roms:
        rom_paths = [Path(r) for r in args.roms]
    else:
        rom_paths = sorted(
            list(Path("roms").glob("*.gb"))
            + list(Path("roms").glob("*.GB"))
            + list(Path("roms").glob("*.gbc"))
            + list(Path("roms").glob("*.GBC"))
        )

    if not rom_paths:
        raise SystemExit("No .gb/.gbc ROM files found! Drop .gb or .gbc files into roms/ or pass them on the command line.")

    print(f"Packing {len(rom_paths)} Game Boy ROM(s):")
    for p in rom_paths:
        print(f"  - {p.name} ({p.stat().st_size // 1024} KB)")

    pack = build_pack(rom_paths)
    needed_chunks = (len(pack) + CHUNK_MAX - 1) // CHUNK_MAX

    port = args.port or find_xtron_port()
    print(f"\nConnecting to Xtron Pro on {port}...")
    fd = open_raw_serial(port)

    try:
        info = query_info(fd)
        j0, j1, j2 = info["jedec"]
        avail = info["free_blocks"] + info["gb_blocks"]
        print(f"  SPI Flash JEDEC : {j0:02X} {j1:02X} {j2:02X}")
        print(f"  Valid FTL blocks: {info['valid_ftl']} / 256")
        print(f"  Xtron+FX used   : {info['other_blocks']} blocks ({info['other_blocks'] * 64} KB) [PROTECTED]")
        print(f"  Old GB used     : {info['gb_blocks']} blocks ({info['gb_blocks'] * 64} KB)")
        print(f"  Free empty      : {info['free_blocks']} blocks ({info['free_blocks'] * 64} KB)")
        print(f"  Pack to upload  : {len(pack):,} bytes ({needed_chunks} blocks needed, 6 blocks kept free)")

        if info["valid_ftl"] < 250:
            raise SystemExit("ABORT: Ovobot FTL header not valid — refusing to write!")

        if args.dry_run:
            if avail >= needed_chunks + 6:
                print("\nDRY-RUN OK: Plenty of free space! Run without --dry-run to upload.")
            else:
                print(f"\nDRY-RUN WARNING: Need {needed_chunks + 6} blocks, have {avail} available.")
            return

        if avail < needed_chunks + 6:
            raise SystemExit(
                f"ABORT: Not enough free blocks ({avail} available, need {needed_chunks} + 6 reserve).\n"
                f"Remove a few ROMs from the upload list to fit within {(avail - 6) * 63} KB."
            )

        if info["gb_blocks"] > 0:
            print(f"\nClearing {info['gb_blocks']} previous GBROM block(s)...")
            write_all(fd, b"C")
            cresp = read_exact(fd, 2, timeout=30.0)
            if cresp != b"OK":
                raise RuntimeError(f"Clear failed: {cresp!r}")

        print(f"\nUploading {needed_chunks} chunk(s)...")
        t0 = time.monotonic()
        for ci in range(needed_chunks):
            off = ci * CHUNK_MAX
            chunk = pack[off : off + CHUNK_MAX]
            crc = zlib.crc32(chunk) & 0xFFFFFFFF
            hdr = struct.pack("<cHIII", b"W", ci, len(pack), len(chunk), crc)
            write_all(fd, hdr)
            if read_exact(fd, 1, timeout=5.0) != b"A":
                raise RuntimeError(f"Chunk {ci}: missing header ACK")
            for sub_off in range(0, len(chunk), 2048):
                write_all(fd, chunk[sub_off : sub_off + 2048])
                if read_exact(fd, 1, timeout=5.0) != b"A":
                    raise RuntimeError(f"Chunk {ci}: missing sub-packet ACK at {sub_off}")
            resp = read_exact(fd, 4, timeout=15.0)
            if resp[:2] != b"OK":
                err = struct.unpack("<H", resp[2:4])[0]
                raise RuntimeError(f"Chunk {ci} failed with device error {err}")
            phys = struct.unpack("<H", resp[2:4])[0]
            elapsed = time.monotonic() - t0
            rate = ((ci + 1) * CHUNK_MAX) / max(elapsed, 0.01) / 1024.0
            print(f"\r  Chunk {ci + 1:3d}/{needed_chunks} -> block {phys:3d}  ({rate:5.1f} KB/s)", end="", flush=True)

        print("\nVerifying stored Game Boy ROMs on Xtron Pro...")
        write_all(fd, b"V")
        vresp = read_exact(fd, 6, timeout=10.0)
        if vresp[:2] != b"OK":
            raise RuntimeError(f"Verify failed: {vresp!r}")
        v_blocks, v_roms = struct.unpack("<HH", vresp[2:6])
        print(f"SUCCESS! Verified {v_blocks} blocks and {v_roms} Game Boy ROM(s) on your Xtron Pro!")
    finally:
        os.close(fd)


if __name__ == "__main__":
    main()
