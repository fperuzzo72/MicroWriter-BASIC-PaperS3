#!/usr/bin/env python3
"""Decode the terminal protocol and print the grid the PaperS3 would paint.

Reads frames from a serial device, a pty or stdin, applies them to a grid
the same way editor/src/terminal/term_main.cpp does, and prints the screen
after every FLUSH (reverse-video cells in brackets is too noisy, so they are
listed by position instead). For checking eink_term.py without the board.

    term_view.py [/dev/pts/N]          # default: stdin
"""
import os
import struct
import sys

SIZE, ROW, CURSOR, FLUSH, HELLO = 0x01, 0x02, 0x03, 0x04, 0x81
LUMA = [0, 11, 59, 70, 30, 41, 60, 85]


def luma(v):
    return LUMA[v & 7] + (15 if v & 8 else 0)


def inverted(attr):
    return luma((attr >> 4) & 7) > luma(attr & 0x0F)


def frames(stream):
    buf = bytearray()
    while True:
        chunk = stream(4096)
        if not chunk:
            return
        buf += chunk
        while True:
            i = buf.find(b"\xa5\x5a")
            if i < 0 or len(buf) < i + 6:
                break
            ftype, ln = buf[i + 2], struct.unpack_from("<H", buf, i + 3)[0]
            if len(buf) < i + 6 + ln:
                break
            body = bytes(buf[i + 2:i + 5 + ln])
            ok = (sum(body) & 0xFF) == buf[i + 5 + ln]
            del buf[:i + 6 + ln]
            if ok:
                yield ftype, body[3:]
            else:
                print("!! bad checksum, frame dropped", file=sys.stderr)


def main():
    if len(sys.argv) > 1:
        fd = os.open(sys.argv[1], os.O_RDONLY | os.O_NOCTTY)
        read = lambda n: os.read(fd, n)  # noqa: E731
    else:
        read = sys.stdin.buffer.read1
    rows = cols = 0
    grid, cursor = [], (0, 0)
    for ftype, p in frames(read):
        if ftype == SIZE:
            rows, cols = p[0], p[1]
            grid = [[(32, 7)] * cols for _ in range(rows)]
            print(f"SIZE {rows}x{cols}")
        elif ftype == ROW and p[0] < rows:
            grid[p[0]] = [struct.unpack_from("<HB", p, 1 + 3 * c) for c in range(min(cols, (len(p) - 1) // 3))]
        elif ftype == CURSOR:
            cursor = (p[0], p[1])
        elif ftype == FLUSH:
            print("+" + "-" * cols + "+")
            inv = []
            for r, row in enumerate(grid):
                print("|" + "".join(chr(cp) for cp, _ in row) + "|")
                inv += [(r, c) for c, (_, a) in enumerate(row) if inverted(a)]
            print("+" + "-" * cols + "+")
            print(f"cursor {cursor}, {len(inv)} reverse-video cells"
                  + (f", first at {inv[0]}" if inv else ""))
            sys.stdout.flush()


if __name__ == "__main__":
    main()
