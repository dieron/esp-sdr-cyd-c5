"""Play the companion phone from a PC with Bluetooth (docs/ble-gps-protocol.md).

Connects to the board, writes FIX records along a fake walk, answers CMD
requests and prints every HIT. Needs `pip install bleak`.

    python tools/ble_fake_phone.py                 # first ESP-SDR-* board found
    python tools/ble_fake_phone.py --seconds 120 --lat 51.4769 --lon -0.0005
    python tools/ble_fake_phone.py --no-fix        # connect without sending positions
    python tools/ble_fake_phone.py --identcell A7  # ask FPV VIDEO to identify cell A7 (REQ)
"""
import argparse
import asyncio
import math
import struct
import sys
import time

from bleak import BleakClient, BleakScanner

BASE = "c5d7{:04x}-5d2b-4f3a-9e61-0b1e5f7a3c42"
SVC, FIX, CMD, HIT, INFO, REQ = (BASE.format(i) for i in range(1, 7))
REQ_STATUS = {0: "accepted", 1: "not ready (open FPV VIDEO on its scan screen)", 2: "bad cell", 3: "unknown op"}
CLASSES = {1: "PAL", 2: "NTSC", 3: "FM", 4: "DIGITAL", 5: "BURSTS", 6: "RADAR"}
NONE32 = 0x7FFFFFFF


def encode_fix(lat, lon, alt_m=100, acc_m=4.0, age_s=0.2, valid=True, mock=True):
    flags = (1 if valid else 0) | 2 | 4 | (8 if mock else 0)
    return struct.pack("<BBiihHIH", 1, flags, round(lat * 1e7), round(lon * 1e7), alt_m,
                       min(65535, round(acc_m * 10)), int(time.time()), min(65535, round(age_s * 10)))


def decode_hit(b):
    if len(b) < 32 or b[0] < 1:
        return None
    (ver, src, seq, boot, mhz, band, ch, cls, lvl, utc, lat, lon, acc, age, d1, d2) = struct.unpack(
        "<BBHHHBBBbIiiHHHH", b[:32])
    return dict(source={1: "FPV", 2: "RADAR"}.get(src & 0x3F, src), sim=bool(src & 0x80), requested=bool(src & 0x40),
                seq=seq, boot=boot,
                mhz=mhz, cell=(chr(band) + str(ch)) if band else "", cls=CLASSES.get(cls, cls), db=lvl,
                utc=utc, lat=None if lat == NONE32 else lat / 1e7, lon=None if lon == NONE32 else lon / 1e7,
                acc_m=None if acc == 0xFFFF else acc / 10, fix_age_s=None if age == 0xFFFF else age,
                detail1=d1, detail2=d2)


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--name", default="ESP-SDR-", help="name prefix or address")
    ap.add_argument("--lat", type=float, default=51.4769)
    ap.add_argument("--lon", type=float, default=-0.0005)
    ap.add_argument("--seconds", type=float, default=60)
    ap.add_argument("--no-fix", action="store_true")
    ap.add_argument("--connect-timeout", type=float, default=30)
    ap.add_argument("--identcell", help="write a REQ: FPV VIDEO identifies this cell (e.g. A7)")
    a = ap.parse_args()

    def match(d, ad):
        return SVC in [u.lower() for u in ad.service_uuids] or (d.name or "").startswith(a.name)             or d.address == a.name

    period = [5.0]
    want_fix = asyncio.Event()
    seen = set()
    t0 = time.time()
    stats = dict(fix=0, hits=0, cmds=0, connects=0)
    req = None
    if a.identcell:
        cell = a.identcell.upper()
        if len(cell) != 2 or cell[0] not in "ABEFRL" or not "1" <= cell[1] <= "8":
            sys.exit("--identcell: a cell such as A7")
        req = struct.pack("<BBH", 1, 1, ord(cell[0]) | int(cell[1]) << 8)

    def on_cmd(_, data):
        stats["cmds"] += 1
        op, seq, arg = struct.unpack("<BBH", bytes(data[:4]))
        print(f"CMD op {op} seq {seq} arg {arg}")
        if op == 3:
            print(f"REQ op {arg >> 8}: {REQ_STATUS.get(arg & 0xFF, arg & 0xFF)}")
        if op == 1:
            want_fix.set()
        elif op == 2:
            period[0] = arg or 1e9

    def on_hit(_, data):
        h = decode_hit(bytes(data))
        if not h:
            return
        key = (h["boot"], h["seq"])
        dup = key in seen
        seen.add(key)
        stats["hits"] += not dup
        print(("DUP " if dup else "HIT ") + " ".join(f"{k}={v}" for k, v in h.items()))

    def pos(t):  # a 40 m circle, one turn a minute
        r = 40 / 111320
        return a.lat + r * math.sin(t * 2 * math.pi / 60), a.lon + r * math.cos(t * 2 * math.pi / 60) / math.cos(
            math.radians(a.lat))

    # The board advertises only in short link windows: scan, connect at once.
    dev = None
    while time.time() - t0 < a.seconds:
        if dev is None:
            dev = await BleakScanner.find_device_by_filter(match, timeout=max(1, a.seconds - (time.time() - t0)))
            if not dev:
                break
            print(f"{time.time() - t0:6.1f}s seen {dev.name} {dev.address}")
        try:
            # by address with a long timeout: the OS connects as soon as the
            # next link window opens
            async with BleakClient(dev.address, timeout=a.connect_timeout,
                                   winrt=dict(use_cached_services=not a.identcell)) as c:
                stats["connects"] += 1
                print(f"{time.time() - t0:6.1f}s connected, mtu {c.mtu_size}")
                info = await c.read_gatt_char(INFO)
                print("INFO", info.decode(errors="replace"))
                await c.start_notify(CMD, on_cmd)
                await c.start_notify(HIT, on_hit)
                if req:  # before the FIX: the board keeps the window open until it has answered
                    await c.write_gatt_char(REQ, req, response=True)
                    print(f"{time.time() - t0:6.1f}s REQ identcell {a.identcell} written")
                    req = None
                last = 0.0
                want_fix.set()  # a FIX on every connection
                while c.is_connected and time.time() - t0 < a.seconds:
                    now = time.time()
                    if not a.no_fix and (want_fix.is_set() or now - last >= period[0]):
                        want_fix.clear()
                        lat, lon = pos(now - t0)
                        await c.write_gatt_char(FIX, encode_fix(lat, lon), response=False)
                        stats["fix"] += 1
                        last = now
                    try:
                        await asyncio.wait_for(want_fix.wait(), 0.2)
                    except asyncio.TimeoutError:
                        pass
        except Exception as e:  # the board may drop the link at will
            print(f"{time.time() - t0:6.1f}s link: {type(e).__name__} {e}")
    print("done", stats)


if __name__ == "__main__":
    asyncio.run(main())
