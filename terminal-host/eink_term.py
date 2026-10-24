#!/usr/bin/env python3
"""Mirror the Linux console to the PaperS3 terminal machine over USB serial.

The keyboard types into the Pi's own console; this reads what the
foreground virtual console shows (/dev/vcsu for characters, /dev/vcsa for
attributes and the cursor) and sends the rows that changed to the PaperS3,
which only paints the grid. Protocol: editor/src/terminal/term_proto.h.

Runs as root (the vcs devices are root:tty 0660) from fsp-terminal.service.
Standard library only.

    eink_term.py [--port /dev/ttyACM0] [--rows 24 --cols 80] [--once]

--once sends a single full screen to the port and exits (no console
resize), for testing against a fake device (a pty) without the PaperS3;
term_view.py decodes what arrives.
"""
import argparse
import glob
import os
import select
import struct
import subprocess
import sys
import termios
import time
import tty

SYNC = b"\xa5\x5a"
SIZE, ROW, CURSOR, FLUSH, HELLO = 0x01, 0x02, 0x03, 0x04, 0x81
KEEPALIVE_S = 5.0     # the PaperS3 shows "lost the Pi" after 15 s of silence
MIN_SEND_S = 0.05     # batch rapid changes; the PaperS3 coalesces further
WRITE_TIMEOUT_S = 5.0
POLL_MS = 200


def log(msg):
    print(msg, flush=True)


def frame(ftype, payload=b""):
    head = bytes([ftype]) + struct.pack("<H", len(payload))
    return SYNC + head + payload + bytes([sum(head + payload) & 0xFF])


def find_port():
    """The S3's USB-Serial-JTAG shows up as an Espressif ttyACM device."""
    by_id = sorted(glob.glob("/dev/serial/by-id/*Espressif*"))
    if by_id:
        return by_id[0]
    acm = sorted(glob.glob("/dev/ttyACM*"))
    return acm[0] if acm else None


def open_port(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    tty.setraw(fd)
    attrs = termios.tcgetattr(fd)
    # Leave DTR/RTS alone when the port closes: on the S3's USB-Serial-JTAG
    # some DTR/RTS combinations reset the chip.
    attrs[2] &= ~termios.HUPCL
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return fd


def active_vt():
    try:
        with open("/sys/class/tty/tty0/active") as f:
            return f.read().strip()  # "tty1"
    except OSError:
        return "tty1"


def set_console_size(vt, rows, cols):
    subprocess.run(["stty", "-F", f"/dev/{vt}", "rows", str(rows), "cols", str(cols)],
                   check=False)


class Screen:
    """One read of the foreground console: rows of (codepoint, attr) and the cursor."""

    def __init__(self, vcsa="/dev/vcsa", vcsu="/dev/vcsu"):
        self.vcsa = os.open(vcsa, os.O_RDONLY)
        self.vcsu = os.open(vcsu, os.O_RDONLY)

    def read(self):
        a = os.pread(self.vcsa, 4 + 2 * 255 * 255, 0)
        rows, cols, cx, cy = a[0], a[1], a[2], a[3]
        u = os.pread(self.vcsu, 4 * rows * cols, 0)
        n = min(len(u) // 4, (len(a) - 4) // 2)
        cps = struct.unpack(f"<{n}I", u[:4 * n])
        out = []
        for r in range(rows):
            cells = bytearray()
            for c in range(cols):
                i = r * cols + c
                cp = cps[i] if i < n else 32
                if cp < 32 or cp > 0xFFFF:
                    cp = 32 if cp < 32 else 0x3F  # control -> space, outside the BMP -> '?'
                cells += struct.pack("<HB", cp, a[4 + 2 * i + 1] if i < n else 7)
            out.append(bytes(cells))
        return rows, cols, out, (cy, cx)

    def fileno(self):
        return self.vcsa


def serve(port, rows, cols, once=False, vcs=("/dev/vcsa", "/dev/vcsu")):
    fd = open_port(port)
    log(f"connected to {port}")
    screen = Screen(*vcs)
    poller = select.poll()
    poller.register(fd, select.POLLIN)
    # vcs devices raise POLLPRI when the console content changes.
    poller.register(screen.fileno(), select.POLLPRI)

    sent_rows, sent_cursor, sent_geom = None, None, None
    vt = None
    last_send = last_traffic = 0.0
    rx = bytearray()

    def write(data):
        # A board that stops reading (hung, or the port is not really it)
        # must not wedge the service: give up and reconnect instead.
        nonlocal last_traffic
        view = memoryview(data)
        deadline = time.monotonic() + WRITE_TIMEOUT_S
        while view:
            try:
                n = os.write(fd, view)
                view = view[n:]
            except BlockingIOError:
                if time.monotonic() > deadline:
                    raise OSError("the PaperS3 stopped reading")
                select.select([], [fd], [], 0.5)
        last_traffic = time.monotonic()

    def full_reset():
        nonlocal sent_rows, sent_cursor, sent_geom
        sent_rows, sent_cursor, sent_geom = None, None, None

    try:
        while True:
            # Keep the console the size of the PaperS3 grid, following VT switches.
            now_vt = active_vt()
            if now_vt != vt and not once:
                vt = now_vt
                set_console_size(vt, rows, cols)
                full_reset()

            r, c, cur_rows, cursor = screen.read()
            now = time.monotonic()
            if sent_geom != (r, c):
                write(frame(SIZE, bytes([r, c])))
                sent_geom, sent_rows = (r, c), [None] * r
            if now - last_send >= MIN_SEND_S:
                batch = bytearray()
                for i, row in enumerate(cur_rows):
                    if sent_rows[i] != row:
                        batch += frame(ROW, bytes([i]) + row)
                        sent_rows[i] = row
                if cursor != sent_cursor:
                    batch += frame(CURSOR, bytes(cursor))
                    sent_cursor = cursor
                if batch:
                    write(batch + frame(FLUSH))
                    last_send = now
                if once:
                    return
            if now - last_traffic >= KEEPALIVE_S:
                write(frame(FLUSH))

            for pfd, ev in poller.poll(POLL_MS):
                if pfd != fd:
                    continue
                if ev & (select.POLLHUP | select.POLLERR):
                    raise OSError("serial port closed")
                rx += os.read(fd, 4096)
                # A HELLO means the PaperS3 (re)booted: send everything again.
                while True:
                    i = rx.find(SYNC)
                    if i < 0 or len(rx) < i + 6:
                        del rx[:max(0, len(rx) - 1) if i < 0 else i]
                        break
                    ftype, ln = rx[i + 2], struct.unpack_from("<H", rx, i + 3)[0]
                    if len(rx) < i + 6 + ln:
                        del rx[:i]
                        break
                    body = rx[i + 2:i + 5 + ln]
                    ok = (sum(body) & 0xFF) == rx[i + 5 + ln]
                    del rx[:i + 6 + ln]
                    if ok and ftype == HELLO:
                        log("HELLO from the PaperS3: sending the whole screen")
                        full_reset()
    finally:
        os.close(fd)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", help="serial device (default: the first Espressif ttyACM)")
    ap.add_argument("--rows", type=int, default=24)
    ap.add_argument("--cols", type=int, default=80)
    ap.add_argument("--once", action="store_true", help="send one full screen and exit")
    ap.add_argument("--vcsa", default="/dev/vcsa", help=argparse.SUPPRESS)  # tests: fake console
    ap.add_argument("--vcsu", default="/dev/vcsu", help=argparse.SUPPRESS)
    args = ap.parse_args()

    waiting = False
    while True:
        port = args.port or find_port()
        if not port or not os.path.exists(port):
            if args.once:
                sys.exit("no serial port")
            if not waiting:
                log("waiting for the PaperS3 on USB (is the Pi in host mode? fsp-usbmode)")
                waiting = True
            time.sleep(2)
            continue
        waiting = False
        try:
            serve(port, args.rows, args.cols, once=args.once, vcs=(args.vcsa, args.vcsu))
            if args.once:
                return
        except OSError as e:
            log(f"link lost: {e}")
            time.sleep(2)


if __name__ == "__main__":
    main()
