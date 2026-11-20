#!/usr/bin/env python3
"""Makes the .bin the PX-42F runs from the linked app: the image (objcopy
-O binary of .image) with its header's sizes and CRC filled in (px_app.h).

    pxbin.py IMAGE SYMBOLS OUT.bin     (SYMBOLS: arm-none-eabi-nm's output)
"""
import os
import re
import struct
import sys
import zlib


def defined(name):
    """A number px_app.h #defines, so the two can't disagree (app.ld's
    ORIGIN is checked against it below, through the header's address)."""
    text = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'px_app.h')).read()
    return int(re.search(r'#define\s+' + name + r'\s+(0x[0-9A-Fa-f]+|\d+)', text).group(1), 0)


BASE, RAM = defined('PX_APP_BASE'), defined('PX_APP_RAM')
MAGIC, HEADER = 0x50415850, 24


def main():
    image_path, symbols_path, out_path = sys.argv[1:4]
    image = bytearray(open(image_path, 'rb').read())
    symbols = {}
    for line in open(symbols_path):
        parts = line.split()
        if len(parts) == 3:
            symbols[parts[2]] = int(parts[0], 16)

    magic, version, _, _, entry, _ = struct.unpack_from('<6I', image, 0)
    if magic != MAGIC or symbols.get('px_app_header') != BASE:
        sys.exit(f'{image_path}: the header is not at 0x{BASE:08X} (px42f/app.ld)')
    if 'px_app_icon' in symbols and symbols['px_app_icon'] != BASE + HEADER:
        sys.exit(f'{image_path}: the icon is not right after the header (px42f/app.ld)')
    bss = symbols['__bss_end'] - symbols['__bss_start']
    if len(image) + bss > RAM:
        sys.exit(f'{out_path}: {len(image) + bss} bytes of code, data and bss: more than the {RAM // 1024} KB an app has')
    struct.pack_into('<II', image, 8, len(image), bss)
    struct.pack_into('<I', image, 20, zlib.crc32(image[HEADER:]))
    open(out_path, 'wb').write(image)
    print(f'{out_path}: {len(image)} bytes, {bss} bytes of bss, '
          f'{RAM - len(image) - bss} bytes left for the heap, API {version}, entry 0x{entry:08X}, '
          f'{"its own icon" if "px_app_icon" in symbols else "no icon (icon.txt)"}')


if __name__ == '__main__':
    main()
