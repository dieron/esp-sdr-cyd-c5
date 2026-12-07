#!/usr/bin/env python3
"""Enter the survey upload token on the board without typing it there.

    python cyd_token.py COM12

Open MENU -> WI-FI SETUP on the board first. Paste the token at the prompt (it
is not shown); the script types it on the board's on-screen keyboard over USB
and presses SAVE. The token goes nowhere else: not into a file, the command
line or the output. --dry-run types a made-up text and leaves without saving.
--stdin takes it from a pipe instead: the bare token, or a SURVEY_TOKEN=... line
as in the service's env file.
"""
import argparse
import getpass
import re
import sys
import time

from cyd_usb import Board

# the on-screen keyboard (main/cyd/cyd_kbd.c): \1 shift, \2 symbols, \3 DEL, \4 space
LAYERS = [
    ["1234567890", "qwertyuiop", "asdfghjkl\3", "\1zxcvbnm\2\4"],
    ["1234567890", "QWERTYUIOP", "ASDFGHJKL\3", "\1ZXCVBNM\2\4"],
    ["!@#$%^&*()", "-_=+[]{}\\|", ";:'\",.<>/\3", "\1?`~.,-_\2\4"],
]
HIT_TOKEN, HIT_BACK, HIT_CLEAR, HIT_SAVE, HIT_KEY0 = 816, 801, 802, 803, 820


def tap(b, x, y):
    """Tap and return what it hit, or None."""
    b.send(f"tap {x} {y}")
    for t in b.lines(2):
        m = re.search(r"CYD-OK tap \d+ \d+ hit (\d+)", t)
        if m:
            return int(m.group(1))
    return None


def key(b, row, col):
    if tap(b, col * 32 + 16, 64 + 36 * row + 18) != HIT_KEY0 + row * 10 + col:
        raise RuntimeError("the board's keyboard is not where it should be")


def find(ch, layer):
    for r, row in enumerate(LAYERS[layer]):
        if ch in row and ch not in "\1\2\3\4":
            return r, row.index(ch)
    return None


def type_text(b, text):
    layer = 0
    for ch in text:
        if not find(ch, layer):
            want = next((n for n in range(3) if find(ch, n)), None)
            if want is None:
                raise RuntimeError("a character the board's keyboard does not have")
            if layer == 2:
                key(b, 3, 8)  # symbols off
                layer = 0
            if want == 1:
                key(b, 3, 0)  # shift, for one letter
                layer = 1
            elif want == 2:
                key(b, 3, 8)
                layer = 2
        key(b, *find(ch, layer))
        if layer == 1:
            layer = 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port")
    ap.add_argument("--dry-run", action="store_true", help="type a made-up text, then leave without saving")
    ap.add_argument("--stdin", action="store_true", help="read the token from standard input")
    a = ap.parse_args()
    if a.dry_run:
        text = "aB3-Zz_9.Qq"
    elif a.stdin:
        text = ""
        for line in sys.stdin.read().replace("﻿", "").splitlines():
            line = line.strip()
            if line.startswith("SURVEY_TOKEN="):
                text = line[len("SURVEY_TOKEN="):].strip().strip("\"'")
                break
            if line and "=" not in line and not text:
                text = line
    else:
        text = getpass.getpass("Upload token (not shown): ").strip()
    if not a.dry_run and not 1 <= len(text) <= 95:
        print("no token received" if not text else "the token must have 1 to 95 characters", file=sys.stderr)
        return 1
    b = Board(a.port)
    time.sleep(0.3)
    if tap(b, 270, 189) != HIT_TOKEN:
        print("open MENU -> WI-FI SETUP on the board first (its first screen)", file=sys.stderr)
        return 1
    time.sleep(0.5)
    saved = False
    try:
        if tap(b, 160, 225) != HIT_CLEAR:
            raise RuntimeError("the token screen did not open")
        type_text(b, text)
        if not a.dry_run:
            saved = tap(b, 266, 225) == HIT_SAVE
            if not saved:
                raise RuntimeError("SAVE was not there")
    except RuntimeError as e:
        print(f"stopped: {e}", file=sys.stderr)
    finally:
        if not saved and not a.dry_run:
            tap(b, 160, 225)  # CLEAR
            tap(b, 50, 225)   # BACK
    if saved:
        print(f"saved, {len(text)} characters; the board shows TOKEN .. and its last four")
    elif a.dry_run:
        print(f"typed: {text}  (not saved; press BACK on the board)")
    return 0 if saved or a.dry_run else 1


if __name__ == "__main__":
    sys.exit(main())
