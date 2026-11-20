#!/usr/bin/env python3
"""The app's icon in the menu, from a picture drawn as text: 32 lines of
32 characters, '#' black, anything else white (shorter lines and missing
lines are white). Writes the C for px_app_icon, which px42f/app.ld puts
right after the header, where the firmware looks for it (px_app.h).

    pxicon.py icon.txt OUT.c
"""
import sys

SIZE = 32


def main():
    src, out = sys.argv[1:3]
    lines = open(src).read().splitlines()
    if len(lines) > SIZE or any(len(l.rstrip()) > SIZE for l in lines):
        sys.exit(f'{src}: more than {SIZE} x {SIZE}')
    data = []
    for y in range(SIZE):
        line = lines[y] if y < len(lines) else ''
        for x in range(0, SIZE, 8):
            byte = 0
            for i in range(8):
                if x + i < len(line) and line[x + i] == '#':
                    byte |= 0x80 >> i
            data.append(byte)
    rows = ',\n'.join('        ' + ', '.join(f'0x{b:02X}' for b in data[r * 4:r * 4 + 4]) for r in range(SIZE))
    # px_app.h's px_app_icon_t, spelled out: an app whose px_app.h is older
    # than the icons gets one without a newer API version.
    open(out, 'w').write(f'''/* Made by px42f/pxicon.py from {src}. */
#include <stdint.h>

__attribute__((section(".px_icon"), used)) const struct {{
    uint32_t magic;
    uint8_t bits[128];
}} px_app_icon = {{
    0x43495850u, /* PX_APP_ICON_MAGIC */
    {{
{rows}
    }},
}};
''')


if __name__ == '__main__':
    main()
