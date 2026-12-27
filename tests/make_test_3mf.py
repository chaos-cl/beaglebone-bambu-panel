#!/usr/bin/env python3
"""Create a synthetic Bambu-style .3mf (Metadata/plate_1.png + dummy gcode/model parts).

usage: make_test_3mf.py OUT.3mf [PLATE_SIZE_PX=512]
Used by `bambu-panel --selftest OUT.3mf` and tests/mock_broker.sh. Python 3 stdlib only.
"""
import math
import struct
import sys
import zipfile
import zlib


def png_rgba(w, h, pixel):
    raw = bytearray()
    for y in range(h):
        raw.append(0)                                   # filter type 0 per scanline
        for x in range(w):
            raw += bytes(pixel(x, y))

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) +
            chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b""))


def plate_pixel(size):
    """Print plate (dark disc, transparent outside) with a green part and a white top."""
    c, r = size / 2.0, size * 0.45

    def pixel(x, y):
        d = math.hypot(x - c, y - c)
        if d > r:
            return (0, 0, 0, 0)
        a = min(255, int((r - d) * 12))
        if 0.29 * size <= x <= 0.71 * size and 0.29 * size <= y <= 0.71 * size and not (
                (x < 0.37 * size or x > 0.63 * size) and (y < 0.37 * size or y > 0.63 * size)):
            return (0, 174, 66, 255) if y > c else (255, 255, 255, 255)   # Bambu green part
        return (int(36 + 40 * x / size), int(40 + 40 * y / size), int(48 + 40 * x / size), a)

    return pixel


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    out = sys.argv[1]
    size = int(sys.argv[2]) if len(sys.argv) > 2 else 512
    gcode = "; test file\n" + "".join("G1 X%.2f Y%.2f E%.3f\n" % (i % 200 * 0.5, i % 120 * 0.5, i * 0.001) for i in range(4000))
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("[Content_Types].xml", '<?xml version="1.0"?><Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"/>')
        z.writestr("_rels/.rels", '<?xml version="1.0"?><Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"/>')
        z.writestr("3D/3dmodel.model", '<?xml version="1.0"?><model unit="millimeter" xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02"/>')
        z.writestr("Metadata/plate_1.png", png_rgba(size, size, plate_pixel(size)))
        z.writestr("Metadata/plate_1.gcode", gcode)
        z.writestr("Metadata/project_settings.config", '{"printer_model": "Bambu Lab A1 mini"}')
    print("wrote", out)


if __name__ == "__main__":
    main()
