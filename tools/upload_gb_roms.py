#!/usr/bin/env python3
"""
upload_gb_roms.py — Safe USB CDC uploader for Game Boy (.gb/.gbc) ROMs
onto the Ovobot Xtron Pro's 16 MB external W25Q128 SPI flash.

Usage:
  python3 tools/upload_gb_roms.py --dry-run
  python3 tools/upload_gb_roms.py                  # merges/adds all *.gb/*.gbc in roms/
  python3 tools/upload_gb_roms.py uCity.gbc        # adds uCity.gbc, KEEPING existing GB games!
  python3 tools/upload_gb_roms.py --replace        # replaces existing GB pack with roms/

Safety & Hash guarantees:
  - Uses ONLY standard Python 3 library (no pyserial needed).
  - NEVER touches Xtron Pro MakeCode/Arcade games, Arduboy FX ("ABFXCART"), or Save States!
  - Compares CRC32 hashes against ROMs already on your Xtron Pro:
      * Same name + same hash  -> kept untouched (skips upload if whole pack matches!)
      * Same name + diff hash  -> updated with the new version
      * New ROM                -> added alongside your existing Game Boy games!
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
        # Write <= 63 bytes + drain so macOS AppleUSBCDC never emits a 0-byte ZLP
        n = os.write(fd, view[sent : sent + 63])
        if n > 0:
            sent += n
            termios.tcdrain(fd)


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


def read_store_range(fd: int, offset: int, length: int) -> bytes:
    out = bytearray()
    while len(out) < length:
        take = min(2048, length - len(out))
        write_all(fd, struct.pack("<cIH", b"R", offset + len(out), take))
        out.extend(read_exact(fd, take, timeout=5.0))
    return bytes(out)


def read_existing_roms(fd: int, gb_total_size: int) -> list[tuple[str, bytes]]:
    if gb_total_size < PACK_HDR_SIZE:
        return []
    hdr = read_store_range(fd, 0, 4096)
    if hdr[:8] != b"GBPACK01":
        return []
    n = struct.unpack_from("<I", hdr, 8)[0]
    if n > 63:
        n = 63
    roms = []
    for i in range(n):
        name_b, off, sz = struct.unpack_from("<32sII", hdr, 16 + i * 64)
        name = name_b.split(b"\x00", 1)[0].decode("ascii", errors="ignore")
        if sz == 0 or off + sz > gb_total_size:
            continue
        data = read_store_range(fd, off, sz)
        roms.append((name, data))
    return roms


def pad_rom(data: bytes) -> bytes:
    pad_len = (len(data) + 16383) & ~16383
    return data if pad_len == len(data) else data + b"\xFF" * (pad_len - len(data))


def build_pack_from_items(items: list[tuple[str, bytes]]) -> bytes:
    if len(items) > 63:
        raise SystemExit("Maximum 63 ROMs per pack.")
    hdr = bytearray(b"\xFF" * PACK_HDR_SIZE)
    body = bytearray()
    entries = []
    cur_off = PACK_HDR_SIZE
    for name, raw in items:
        data = pad_rom(raw)
        entries.append((name[:31], cur_off, len(data)))
        body.extend(data)
        cur_off += len(data)
    struct.pack_into("<8sII", hdr, 0, b"GBPACK01", len(entries), 0)
    for i, (name, off, sz) in enumerate(entries):
        name_b = name.encode("ascii", errors="ignore")[:31]
        struct.pack_into("<32sII24x", hdr, 16 + i * 64, name_b, off, sz)
    return bytes(hdr) + bytes(body)


def main() -> None:
    ap = argparse.ArgumentParser(description="Upload Game Boy (.gb/.gbc) ROMs safely to Xtron Pro 16 MB SPI flash")
    ap.add_argument("roms", nargs="*", help="Paths to .gb/.gbc files (default: all *.gb/*.gbc in roms/)")
    ap.add_argument("--port", default=None, help="Serial port (default: auto-detect)")
    ap.add_argument("--replace", action="store_true", help="Replace existing GB pack instead of keeping existing games")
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

    new_items: list[tuple[str, bytes]] = []
    for p in rom_paths:
        data = p.read_bytes()
        if len(data) < 32768:
            raise SystemExit(f"{p.name}: too small ({len(data)} bytes) to be a valid Game Boy ROM")
        name = p.stem.upper().replace("_", " ")[:31]
        new_items.append((name, pad_rom(data)))

    port = args.port or find_xtron_port()
    print(f"Connecting to Xtron Pro on {port}...")
    fd = open_raw_serial(port)

    try:
        info = query_info(fd)
        j0, j1, j2 = info["jedec"]
        avail = info["free_blocks"] + info["gb_blocks"]
        print(f"  SPI Flash JEDEC : {j0:02X} {j1:02X} {j2:02X}")
        print(f"  Valid FTL blocks: {info['valid_ftl']} / 256")
        print(f"  Xtron+FX+Saves  : {info['other_blocks']} blocks ({info['other_blocks'] * 64} KB) [PROTECTED]")
        print(f"  Current GB used : {info['gb_blocks']} blocks ({info['gb_blocks'] * 64} KB)")
        print(f"  Free empty      : {info['free_blocks']} blocks ({info['free_blocks'] * 64} KB)")

        if info["valid_ftl"] < 250:
            raise SystemExit("ABORT: Ovobot FTL header not valid — refusing to write!")

        existing_items: list[tuple[str, bytes]] = []
        if info["gb_blocks"] > 0 and info["gb_total_size"] >= PACK_HDR_SIZE:
            print("Checking existing Game Boy ROM hashes on Xtron Pro...")
            try:
                existing_items = read_existing_roms(fd, info["gb_total_size"])
            except Exception:
                existing_items = []

        existing_by_name = {n: (d, zlib.crc32(d) & 0xFFFFFFFF) for n, d in existing_items}
        existing_hashes = {zlib.crc32(d) & 0xFFFFFFFF for _, d in existing_items}

        if args.replace:
            final_items = new_items
        else:
            # Merge: preserve existing games, skip content-hash duplicates (even if renamed!),
            # update if same name has new content, append new ROMs!
            merged = list(existing_items)
            idx_by_name = {n: idx for idx, (n, _) in enumerate(merged)}
            seen_hashes = set(existing_hashes)
            for name, data in new_items:
                new_crc = zlib.crc32(data) & 0xFFFFFFFF
                if new_crc in seen_hashes:
                    print(f"  [SKIP DUPLICATE] {name} (content hash {new_crc:08X} already on Xtron Pro)")
                    continue
                if name in idx_by_name:
                    old_crc = existing_by_name[name][1]
                    print(f"  [UPDATE]    {name} (hash {old_crc:08X} -> {new_crc:08X})")
                    merged[idx_by_name[name]] = (name, data)
                    seen_hashes.add(new_crc)
                else:
                    print(f"  [ADD]       {name} ({len(data) // 1024} KB, hash {new_crc:08X})")
                    idx_by_name[name] = len(merged)
                    merged.append((name, data))
                    seen_hashes.add(new_crc)
            final_items = merged

        # Check if final pack is byte-for-byte identical to what's already stored!
        final_pack = build_pack_from_items(final_items)
        if existing_items:
            old_pack = build_pack_from_items(existing_items)
            if (zlib.crc32(old_pack) == zlib.crc32(final_pack)) and (len(old_pack) == len(final_pack)):
                print("\nAll ROM hashes already match what is on your Xtron Pro — nothing deleted or rewritten!")
                return

        needed_chunks = (len(final_pack) + CHUNK_MAX - 1) // CHUNK_MAX
        print(f"\nFinal pack: {len(final_items)} ROM(s), {len(final_pack):,} bytes ({needed_chunks} blocks needed, 6 kept free)")

        if args.dry_run:
            if avail >= needed_chunks + 6:
                print("DRY-RUN OK: Plenty of free space! Run without --dry-run to upload.")
            else:
                print(f"DRY-RUN WARNING: Need {needed_chunks + 6} blocks, have {avail} available.")
            return

        if avail < needed_chunks + 6:
            raise SystemExit(
                f"ABORT: Not enough free blocks ({avail} available, need {needed_chunks} + 6 reserve).\n"
                f"Use --replace or remove a few ROMs to fit within {(avail - 6) * 63} KB."
            )

        if info["gb_blocks"] > 0:
            print(f"Updating GB pack (clearing {info['gb_blocks']} old block(s) with different hash)...")
            write_all(fd, b"C")
            cresp = read_exact(fd, 2, timeout=30.0)
            if cresp != b"OK":
                raise RuntimeError(f"Clear failed: {cresp!r}")
            time.sleep(0.15)

        print(f"Uploading {needed_chunks} chunk(s)...")
        t0 = time.monotonic()
        for ci in range(needed_chunks):
            off = ci * CHUNK_MAX
            chunk = final_pack[off : off + CHUNK_MAX]
            crc = zlib.crc32(chunk) & 0xFFFFFFFF
            hdr = struct.pack("<cHIII", b"W", ci, len(final_pack), len(chunk), crc)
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
