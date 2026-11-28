#!/usr/bin/env python3
"""
Take screenshots of the display over USB serial and save them as PNG files (docs/ previews).

The firmware answers "shot N" (N = 0 info, 1 tiles, 2 covers, 3 energy) by switching to that screen,
redrawing it and sending its framebuffer: a line "SHOT 960 540", then 960*540/2 raw bytes
(2 pixels per byte, low nibble = even x, 0 = black .. 15 = white).

usage: screenshot.py PORT [OUT_DIR]
       python scripts/screenshot.py COM11 docs
Needs pyserial (bundled with PlatformIO: ~/.platformio/penv/Scripts/python.exe). Close the serial monitor first.
"""
import struct, sys, time, zlib

import serial

SCREENS = [(0, "preview.png"), (1, "preview_tiles.png"), (2, "preview_covers.png"), (3, "preview_energy.png")]


def write_png(path, width, height, gray_rows):
    """8-bit grayscale PNG from a list of row byte strings."""
    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    raw = b"".join(b"\x00" + row for row in gray_rows)
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 9))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def shot(port, n):
    port.reset_input_buffer()
    port.write(f"shot {n}\n".encode())
    deadline = time.time() + 30
    while time.time() < deadline:
        line = port.readline().decode("utf-8", "replace").strip()
        if line.startswith("SHOT ERR"):
            raise RuntimeError("firmware has no framebuffer")
        if line.startswith("SHOT "):
            w, h = map(int, line.split()[1:3])
            size = w * h // 2
            data = port.read(size)
            if len(data) != size:
                raise RuntimeError(f"short read: {len(data)} of {size} bytes")
            return w, h, data
        if line:
            print("  log:", line)
    raise RuntimeError("no SHOT header (is the firmware up to date and the monitor closed?)")


def to_rows(w, h, data):
    lut = bytes(v * 17 for v in range(16))
    rows = []
    for y in range(h):
        packed = data[y * w // 2:(y + 1) * w // 2]
        row = bytearray(w)
        row[0::2] = bytes(lut[b & 0x0F] for b in packed)
        row[1::2] = bytes(lut[b >> 4] for b in packed)
        rows.append(bytes(row))
    return rows


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(1)
    out_dir = sys.argv[2] if len(sys.argv) > 2 else "docs"
    port = serial.Serial()
    port.port = sys.argv[1]
    port.baudrate = 115200
    port.timeout = 10
    port.dtr = False            # do not reset the board when opening the port
    port.rts = False
    port.open()
    try:
        for n, name in SCREENS:
            print(f"screen {n} -> {out_dir}/{name}")
            w, h, data = shot(port, n)
            write_png(f"{out_dir}/{name}", w, h, to_rows(w, h, data))
        port.write(b"shot 0\n")     # leave the display on the info screen
    finally:
        port.close()


if __name__ == "__main__":
    main()
