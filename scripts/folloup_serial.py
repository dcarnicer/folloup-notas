#!/usr/bin/env python3
"""Drive the Waveshare 3.97 over its USB console: screenshots, button presses, commands.

`screenshot` and `cmd` work on every build; `key` and `awake` need the test build
(sdkconfig.test, CONFIG_FOLLOWUP_SERIAL_TEST_HOOKS), which also keeps the board out of
auto-sleep: light sleep drops the S3's USB link and the console with it.

Needs pyserial (the ESP-IDF Python environment has it). The port is found by the board's
USB serial number unless --port is given. Opening the port with DTR/RTS asserted resets
the board, so they are cleared before opening.

If another program already holds the console and relays commands from a FIFO into it
while appending everything it reads to a log file, pass --fifo and --log to go through it.

Examples:
    folloup_serial.py screenshot /tmp/pantalla.png
    folloup_serial.py key boot            # BOOT tap (locks / unlocks)
    folloup_serial.py key fn              # rocker OK
    folloup_serial.py key down
    folloup_serial.py key fn long 3000    # rocker held 3 s
    folloup_serial.py awake off           # let it sleep again
    folloup_serial.py cmd status
"""

from __future__ import annotations

import argparse
import base64
import os
import re
import struct
import subprocess
import sys
import time
import zlib

BOARD_SERIAL = "44:B1:76:C0:DE:7C"
RAW_WIDTH = 800
RAW_HEIGHT = 480
CHUNK_RE = re.compile(rb"^SS (\d+) ([A-Za-z0-9+/=]+)\s*$")


def find_port() -> str:
    """macOS: the usbmodem device whose USB serial number is the board's MAC."""
    out = subprocess.run(["ioreg", "-r", "-c", "IOUSBHostDevice", "-l", "-w0"],
                         capture_output=True, text=True, check=False).stdout
    found = False
    for line in out.splitlines():
        if f'"USB Serial Number" = "{BOARD_SERIAL}"' in line:
            found = True
        elif found and '"IOCalloutDevice" = "/dev/cu.usbmodem' in line:
            return line.split("= ")[1].strip().strip('"')
    sys.exit(f"board {BOARD_SERIAL} not found on USB (asleep, or the cable is out?)")


class DirectLink:
    def __init__(self, port: str) -> None:
        import serial  # noqa: PLC0415 (optional dependency)

        self.port = serial.Serial()
        self.port.port = port
        self.port.baudrate = 115200
        self.port.timeout = 0.2
        self.port.dtr = False
        self.port.rts = False
        self.port.open()
        self.buffer = b""

    def send(self, line: str) -> None:
        self.port.write((line + "\r\n").encode())

    def read(self) -> bytes:
        return self.port.read(8192)


class LogLink:
    """Through a console holder that relays FIFO lines and appends output to a log."""

    def __init__(self, fifo: str, log: str) -> None:
        self.fifo = fifo
        self.log = open(log, "rb")  # noqa: SIM115
        self.log.seek(0, os.SEEK_END)

    def send(self, line: str) -> None:
        with open(self.fifo, "w") as fifo:
            fifo.write(line + "\n")

    def read(self) -> bytes:
        data = self.log.read()
        if not data:
            time.sleep(0.1)
        return data


def lines_until(link, end_markers: tuple[bytes, ...], timeout: float):
    """Yields complete lines until one starts with an end marker (included) or timeout."""
    deadline = time.time() + timeout
    pending = b""
    while time.time() < deadline:
        pending += link.read()
        while b"\n" in pending:
            line, pending = pending.split(b"\n", 1)
            line = line.rstrip(b"\r")
            yield line
            if line.startswith(end_markers):
                return
    raise TimeoutError(f"no {end_markers[0].decode()} within {timeout:.0f} s")


def png_bytes(width: int, height: int, rows: list[bytes]) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(
            ">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    raw = b"".join(b"\x00" + row for row in rows)
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def portrait_rows(frame: bytes) -> list[bytes]:
    """The panel is drawn in portrait (480x800): portrait (x, y) is raw (y, 479 - x)."""
    stride = RAW_WIDTH // 8
    rows = []
    for y in range(RAW_WIDTH):
        row = bytearray(RAW_HEIGHT)
        byte_col, mask = y // 8, 0x80 >> (y & 7)
        for x in range(RAW_HEIGHT):
            white = frame[(RAW_HEIGHT - 1 - x) * stride + byte_col] & mask
            row[x] = 255 if white else 0
        rows.append(bytes(row))
    return rows


def screenshot(link, args) -> None:
    size = RAW_WIDTH * RAW_HEIGHT // 8
    for attempt in range(3):
        link.send("screenshot")
        frame = bytearray(size)
        seen = set()
        for line in lines_until(link, (b"SCREENSHOT_END", b"SCREENSHOT_ERR"), args.timeout):
            if line.startswith(b"SCREENSHOT_ERR"):
                sys.exit(line.decode(errors="replace"))
            match = CHUNK_RE.match(line)
            if not match:
                continue
            offset = int(match.group(1))
            try:
                data = base64.b64decode(match.group(2), validate=True)
            except ValueError:
                continue
            if offset + len(data) <= size:
                frame[offset:offset + len(data)] = data
                seen.add(offset)
        expected = set(range(0, size, 48))
        if seen >= expected:
            break
        print(f"{len(expected - seen)} chunks garbled by log output; retrying", file=sys.stderr)
    else:
        sys.exit("screenshot incomplete after 3 attempts")
    if args.raw:
        with open(args.raw, "wb") as out:
            out.write(frame)
    with open(args.output, "wb") as out:
        out.write(png_bytes(RAW_HEIGHT, RAW_WIDTH, portrait_rows(bytes(frame))))
    print(args.output)


def reply(link, command: str, markers: tuple[bytes, ...], timeout: float) -> None:
    link.send(command)
    for line in lines_until(link, markers, timeout):
        if line.startswith(markers):
            print(line.decode(errors="replace"))
            if b"_ERR" in line:
                sys.exit(1)


def cmd(link, args) -> None:
    link.send(" ".join(args.command))
    deadline = time.time() + args.wait
    while time.time() < deadline:
        data = link.read()
        if data:
            sys.stdout.write(data.decode("utf-8", "replace"))
            sys.stdout.flush()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--port", help="serial port (default: found by USB serial number)")
    parser.add_argument("--fifo", help="send commands through this FIFO instead of the port")
    parser.add_argument("--log", help="read replies from this growing log (with --fifo)")
    parser.add_argument("--timeout", type=float, default=15.0)
    sub = parser.add_subparsers(dest="action", required=True)
    shot = sub.add_parser("screenshot", help="save the screen as a PNG (480x800)")
    shot.add_argument("output")
    shot.add_argument("--raw", help="also save the raw framebuffer")
    key = sub.add_parser("key", help="press a button (test build)")
    key.add_argument("button", choices=("boot", "fn", "up", "down"))
    key.add_argument("gesture", nargs="?", default="click", choices=("click", "double", "long"))
    key.add_argument("ms", nargs="?", type=int, help="hold time for long")
    awake = sub.add_parser("awake", help="keep the board out of auto-sleep (test build)")
    awake.add_argument("state", nargs="?", choices=("on", "off"))
    run = sub.add_parser("cmd", help="run a console command and print what comes back")
    run.add_argument("command", nargs="+")
    run.add_argument("--wait", type=float, default=3.0)
    args = parser.parse_args()

    if args.fifo or args.log:
        if not (args.fifo and args.log):
            parser.error("--fifo and --log go together")
        link = LogLink(args.fifo, args.log)
    else:
        link = DirectLink(args.port or find_port())

    if args.action == "screenshot":
        screenshot(link, args)
    elif args.action == "key":
        parts = ["key", args.button, args.gesture] + ([str(args.ms)] if args.ms else [])
        reply(link, " ".join(parts), (b"KEY_OK", b"KEY_ERR", b"Unrecognized command"),
              args.timeout)
    elif args.action == "awake":
        reply(link, "awake" + (f" {args.state}" if args.state else ""),
              (b"AWAKE", b"Unrecognized command"), args.timeout)
    else:
        cmd(link, args)


if __name__ == "__main__":
    main()
