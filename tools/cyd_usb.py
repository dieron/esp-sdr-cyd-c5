#!/usr/bin/env python3
"""Talk to ESP-SDR on the NM-CYD-C5 over its native USB port.

    python cyd_usb.py COM12 shot [file.png] [ui]   screenshot of the screen now ("ui": with the
        open LIST, popup or keypad, which plain shots leave out)
    python cyd_usb.py COM12 ls [dir]               list the SD card
    python cyd_usb.py COM12 get <path> [out]       copy one file off the SD card
    python cyd_usb.py COM12 getdir <dir> [outdir]  copy a whole directory (e.g. screenshots, radar)
    python cyd_usb.py COM12 tap <x> <y>            tap the screen at x, y (320 x 240)
    python cyd_usb.py COM12 info                   firmware version, plugin, frequency
    python cyd_usb.py COM12 log [outdir]           copy the evidence log (kept in flash) into files
    python cyd_usb.py COM12 logclear               empty the evidence log
    python cyd_usb.py COM12 ident <mhz> [save]     identify a signal as FPV VIDEO does
    python cyd_usb.py COM12 identcell <cell>       FPV VIDEO scan: identify that cell (A7) now, busy
        or not; tap it afterwards for the details panel
    python cyd_usb.py COM12 wifiwatch [mute <s>]   WI-FI WATCH: state, pings, last seconds and the
        drops with their causes ("mute": ignore the router's beacons s seconds, a test)
    python cyd_usb.py COM12 wifichan               WI-FI CHANNELS: airtime statistics of each
        channel measured so far (busy share and its kinds per mille, mains score, last listen)
    python cyd_usb.py COM12 survey                 SURVEY: state and counts (no names or addresses)
    python cyd_usb.py COM12 iq <mhz> [20|80] [count] [outdir]
        raw captures (20 or 80 MS/s) saved as SigMF in outdir (default "iq"),
        for tools/fpv_iq_report.py: snapshots without an SD card
    python cyd_usb.py COM12 monitor [--shots DIR] [--commands FILE]
        print the log; save every screenshot (BOOT key held 1 s, or a "shot"
        command) as PNG in DIR; send each line appended to FILE as a command.

The C5 has no USB device stack, only the USB serial/JTAG port, so the SD card
can't show up as a drive; these commands are the way to reach it without
taking the card out. Needs pyserial (pip install pyserial).
"""
import argparse
import json
import os
import re
import struct
import sys
import time
import zlib

import serial


def png_bytes(width, height, rows):
    """rows: list of bytes of 8-bit RGB triplets."""
    raw = b"".join(b"\x00" + bytes(r) for r in rows)

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")


def rgb565_row(hexline, width):
    data = bytes.fromhex(hexline)
    out = bytearray()
    for x in range(width):
        v = (data[2 * x] << 8) | data[2 * x + 1]  # big-endian RGB565 (the SPI wire order)
        r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
        out += bytes(((r * 255 + 15) // 31, (g * 255 + 31) // 63, (b * 255 + 15) // 31))
    return out


class Board:
    def __init__(self, port):
        self.s = serial.Serial()
        self.s.port, self.s.baudrate, self.s.timeout = port, 115200, 0.2
        self.s.dtr, self.s.rts = True, False  # don't reset the board
        self.s.open()
        self.buf = b""

    def send(self, line):
        self.s.write((line.strip() + "\n").encode())

    def lines(self, timeout):
        """Yield decoded lines until timeout seconds pass without one."""
        last = time.time()
        while time.time() - last < timeout:
            self.buf += self.s.read(65536)
            *ls, self.buf = self.buf.split(b"\n")
            for l in ls:
                last = time.time()
                yield l.decode("ascii", "replace").rstrip("\r")


class ShotCollector:
    def __init__(self):
        self.cur = None

    def feed(self, t):
        """Returns (width, height, rows) when a screenshot completes."""
        if t.startswith("CYD-SHOT BEGIN"):
            _, _, w, h = t.split()
            self.cur = (int(w), int(h), {})
        elif t.startswith("CYD-SHOT END") and self.cur:
            w, h, rows = self.cur
            self.cur = None
            return w, h, [rows.get(y, bytearray(w * 3)) for y in range(h)]
        elif t.startswith("CYD-SHOT ") and self.cur:
            _, y, hx = t.split()
            self.cur[2][int(y)] = rgb565_row(hx, self.cur[0])
        return None


def save_png(shot, path):
    w, h, rows = shot
    with open(path, "wb") as f:
        f.write(png_bytes(w, h, rows))
    print("saved", path, flush=True)


def cmd_shot(b, out, ui=False):
    b.send("shot ui" if ui else "shot")
    sc = ShotCollector()
    for t in b.lines(8):
        shot = sc.feed(t)
        if shot:
            save_png(shot, out or time.strftime("cyd-%Y%m%d-%H%M%S.png"))
            return 0
    print("no screenshot received", file=sys.stderr)
    return 1


def cmd_ls(b, d):
    b.send("ls " + d)
    entries = []
    for t in b.lines(5):
        if t.startswith("CYD-ERR"):
            print(t, file=sys.stderr)
            return None
        if t == "CYD-LS END":
            return entries
        if t.startswith("CYD-LS "):
            _, size, name = t.split(" ", 2)
            entries.append((int(size), name))
    return entries


def drain(b, quiet=1.0):
    """Throw away what an interrupted transfer left behind (until the board is
    quiet for a moment; its 5 s status line does not count)."""
    for _ in b.lines(quiet):
        pass


def cmd_get(b, path, out):
    drain(b)
    b.send("get " + path)
    data, size, part = bytearray(), None, ""
    for t in b.lines(5):
        if "CYD-ERR" in t:
            print(t, file=sys.stderr)
            return 1
        if "CYD-FILE BEGIN" in t:
            size = int(t[t.index("CYD-FILE BEGIN"):].split()[2])
            continue
        if size is None:
            continue
        if "CYD-FILE END" in t:
            crc = int(t[t.index("CYD-FILE END"):].split()[2], 16)
            if size != len(data) or zlib.crc32(data) & 0xFFFFFFFF != crc:
                print(f"{path}: transfer error (size {len(data)}/{size})", file=sys.stderr)
                return 1
            with open(out, "wb") as f:
                f.write(data)
            print(f"{path} -> {out} ({len(data)} bytes)")
            return 0
        # a line holds 256 bytes; a log line of another task may cut it in two
        want = 2 * min(256, size - len(data))
        i = t.find("CYD-FILE ")
        hx = re.match(r"[0-9a-f]*", t[i + 9:] if i >= 0 else t).group(0)
        part = hx if i >= 0 else part + hx if part else ""
        if want and len(part) >= want:
            data += bytes.fromhex(part[:want])
            part = ""
    print(f"{path}: no reply", file=sys.stderr)
    return 1


def cmd_iq(b, mhz, rate, count, out):
    """Captures at mhz to out/usb_<mhz>_<rate>M_<time>_<i>.sigmf-* (ci16_le)."""
    os.makedirs(out, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    for k in range(count):
        b.send(f"iq {mhz} {rate}")
        head, words = None, []
        for t in b.lines(5):
            m = re.search(r"CYD-IQ BEGIN (\d+) (\d+) (\d+) (\d+) (\d+)", t)
            if m:
                head, words = [int(v) for v in m.groups()], []
            elif t.startswith("CYD-ERR"):
                print(t, file=sys.stderr)
                return 1
            elif t == "CYD-IQ END" and head:
                for t in b.lines(1):  # the board's OFDM verdict on these samples (20 MS/s)
                    if t.startswith("CYD-INFO ofdm"):
                        print(t)
                        break
                break
            elif t.startswith("CYD-IQ ") and head:
                _, at, hx = t.split()
                if int(at) != len(words):
                    print(f"lost data at word {len(words)}", file=sys.stderr)
                    return 1
                words += [int(hx[i:i + 8], 16) for i in range(0, len(hx), 8)]
        else:
            print("no capture received", file=sys.stderr)
            return 1
        f_mhz, fs, filt, n, utc = head
        if len(words) != n:
            print(f"got {len(words)} of {n} samples", file=sys.stderr)
            return 1
        data = bytearray()
        for w in words:  # bits 0-9 I, bits 10-19 -Q, signed 10-bit (as fpv_ident.c writes them)
            i, q = w & 0x3FF, (w >> 10) & 0x3FF
            i, q = i - 1024 if i & 512 else i, q - 1024 if q & 512 else q
            data += struct.pack("<hh", i, -q)
        name = os.path.join(out, f"usb_{f_mhz}_{fs // 1000000}M_{stamp}_{k + 1}")
        with open(name + ".sigmf-data", "wb") as f:
            f.write(data)
        cap = {"core:sample_start": 0, "core:frequency": f_mhz * 1e6}
        if utc > 1600000000:
            cap["core:datetime"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(utc))
        meta = {"global": {"core:datatype": "ci16_le", "core:sample_rate": fs, "core:version": "1.0.0",
                           "core:hw": "ESP32-C5 Wi-Fi receiver (ESP-SDR), NM-CYD-C5",
                           "core:description": f"USB capture {f_mhz} MHz, {fs // 1000000} MS/s"
                                               + (f", {filt} MHz filter" if filt else ", no filter"),
                           "espsdr:filter_mhz": filt},
                "captures": [cap], "annotations": []}
        with open(name + ".sigmf-meta", "w", encoding="utf-8") as f:
            json.dump(meta, f, indent=1)
        print("saved", name + ".sigmf-data", flush=True)
    return 0


def cmd_monitor(b, shots, commands):
    sc = ShotCollector()
    pos = os.path.getsize(commands) if commands and os.path.exists(commands) else 0
    if shots:
        os.makedirs(shots, exist_ok=True)
    while True:
        if commands and os.path.exists(commands):
            size = os.path.getsize(commands)
            if size > pos:
                with open(commands, "r") as f:
                    f.seek(pos)
                    for line in f.read().splitlines():
                        if line.strip():
                            b.send(line)
                            print(">>", line.strip(), flush=True)
                pos = size
            elif size < pos:
                pos = size
        for t in b.lines(0.3):
            shot = sc.feed(t)
            if shot and shots:
                save_png(shot, os.path.join(shots, time.strftime("cyd-%Y%m%d-%H%M%S.png")))
            elif not t.startswith("CYD-SHOT"):
                print(t, flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port")
    ap.add_argument("command", choices=["shot", "ls", "get", "getdir", "tap", "info", "log", "logclear", "ident", "identcell", "iq",
                                           "wifichan", "wifiwatch", "survey", "monitor"])
    ap.add_argument("args", nargs="*")
    ap.add_argument("--shots", help="monitor: directory for screenshots")
    ap.add_argument("--commands", help="monitor: file whose new lines are sent as commands")
    a = ap.parse_args()
    b = Board(a.port)
    if a.command == "shot":
        ui = "ui" in a.args
        names = [x for x in a.args if x != "ui"]
        return cmd_shot(b, names[0] if names else None, ui)
    if a.command == "ls":
        entries = cmd_ls(b, a.args[0] if a.args else "")
        if entries is None:
            return 1
        for size, name in entries:
            print(f"{size:10d}  {name}")
        return 0
    if a.command == "get":
        if not a.args:
            ap.error("get needs a path")
        return cmd_get(b, a.args[0], a.args[1] if len(a.args) > 1 else os.path.basename(a.args[0]))
    if a.command == "getdir":
        d = a.args[0] if a.args else "screenshots"
        out = a.args[1] if len(a.args) > 1 else d.strip("/").replace("/", "_")
        os.makedirs(out, exist_ok=True)
        entries = cmd_ls(b, d)
        if entries is None:
            return 1
        bad = 0
        for size, name in entries:
            if not name.endswith("/"):
                bad |= cmd_get(b, d.rstrip("/") + "/" + name, os.path.join(out, name.lower()))
        return bad
    if a.command == "log":
        out = a.args[0] if a.args else "cyd-log"
        os.makedirs(out, exist_ok=True)
        b.send("log")
        files, total = {}, None
        for t in b.lines(5):
            m = re.search(r"CYD-LOG BEGIN (\d+)", t)
            if m:  # may follow a log line that had no newline yet
                total = int(m.group(1))
            elif t == "CYD-LOG END":
                for name, ls in files.items():
                    with open(os.path.join(out, name), "w") as f:
                        f.write("\n".join(ls) + "\n")
                    print(f"{os.path.join(out, name)}: {len(ls)} lines")
                if not files:
                    print(f"log is empty ({total} bytes)")
                return 0
            elif t.startswith("CYD-LOG ") and total is not None:
                # erased flash (0xff) between records arrives as junk: drop it
                rec = "".join(ch for ch in t[8:] if " " <= ch <= "~")
                name, sep, line = rec.partition("|")
                if not sep or not re.fullmatch(r"[A-Za-z0-9_.-]{1,40}", name):
                    continue
                files.setdefault(name, []).append(line)
        print("no complete log received", file=sys.stderr)
        return 1
    if a.command == "iq":
        if not a.args:
            ap.error("iq needs a frequency in MHz")
        rate = int(a.args[1]) if len(a.args) > 1 else 20
        count = int(a.args[2]) if len(a.args) > 2 else 1
        return cmd_iq(b, int(a.args[0]), rate, count, a.args[3] if len(a.args) > 3 else "iq")
    if a.command == "ident":
        if not a.args:
            ap.error("ident needs a frequency in MHz")
        b.send("ident " + " ".join(a.args[:2]))
        for t in b.lines(8):
            if "CYD-" in t:  # a board log line can be cut by it
                t = t[t.index("CYD-"):]
                print(t)
                if t.startswith(("CYD-IDENT", "CYD-ERR")):
                    return 0 if t.startswith("CYD-IDENT") else 1
        return 1
    if a.command == "identcell":
        if len(a.args) != 1:
            ap.error("identcell needs a cell such as A7")
        b.send("identcell " + a.args[0])
        for t in b.lines(12):
            if "CYD-ERR" in t:  # a board log line can be cut by it
                print(t[t.index("CYD-ERR"):])
                return 1
            if "CYD-OK" in t or "fpv: ofdm" in t or "fpv: wifi" in t or "fpv: width" in t:
                print(t)
            if "fpv: ident " in t:
                print(t)
                return 0
        return 1
    if a.command == "wifichan":
        b.send("wifichan")
        for t in b.lines(5):
            for tag in ("CYD-ERR", "CYD-WCH"):
                if tag in t:  # a board log line can be cut by it
                    t = t[t.index(tag):]
                    print(t)
                    if t.startswith("CYD-ERR"):
                        return 1
                    if t == "CYD-WCH END":
                        return 0
                    break
        return 1
    if a.command == "wifiwatch":
        b.send(" ".join(["wifiwatch"] + a.args))
        for t in b.lines(5):
            for tag in ("CYD-ERR", "CYD-OK", "CYD-WW"):
                if tag in t:  # a board log line can be cut by it
                    t = t[t.index(tag):]
                    print(t)
                    if t.startswith("CYD-ERR"):
                        return 1
                    if t.startswith("CYD-OK") or t in ("CYD-WW END", "CYD-WW not running"):
                        return 0
                    break
        return 1
    if a.command == "survey":
        b.send("survey")
        for t in b.lines(3):
            for tag in ("CYD-ERR", "CYD-SV"):
                if tag in t:
                    print(t[t.index(tag):])
                    if tag == "CYD-ERR" or "not running" in t:
                        return 1
                    if "CYD-SVC" in t:
                        return 0
                    break
        return 1
    if a.command == "logclear":
        b.send("logclear")
    elif a.command == "tap":
        if len(a.args) != 2:
            ap.error("tap needs x and y")
        b.send(f"tap {a.args[0]} {a.args[1]}")
    elif a.command == "info":
        b.send("info")
    else:
        return cmd_monitor(b, a.shots, a.commands)
    for t in b.lines(2):
        if t.startswith("CYD-"):
            print(t)
            return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
