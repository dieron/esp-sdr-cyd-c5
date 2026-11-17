"""Look closer at the radio snapshots the FPV VIDEO plugin saves (SD card, iq/).

When the board finds a "DIGITAL?" channel it identifies it and saves the raw
snapshots as SigMF (ci16_le): three at 20 MS/s for the OFDM test and one at
80 MS/s for the bandwidth. This script turns a folder of them into one HTML
page: spectrum, spectrogram, power over time, the cyclic-prefix test and a
search for Wi-Fi preambles, next to what the board decided.

    python tools/fpv_iq_report.py E:\\iq                 # SD card folder -> E:\\iq\\report.html
    python tools/fpv_iq_report.py E:\\iq --out r.html
    python tools/fpv_iq_report.py --selftest            # the checks on synthetic signals

Needs numpy and matplotlib. The files open in other SigMF tools too
(inspectrum, GNU Radio, sigmf-python).
"""
import argparse
import base64
import glob
import html
import io
import json
import os
import sys

import numpy as np

KNOWN_SYMBOLS_US = {  # useful OFDM symbol lengths (without the cyclic prefix)
    3.2: "Wi-Fi 802.11a/n/ac (and OpenIPC)",
    12.8: "Wi-Fi 802.11ax data",
    66.67: "LTE-like numerology (15 kHz subcarriers)",
}


# ---------- loading ----------

def load(meta_path):
    with open(meta_path, encoding="utf-8") as f:
        meta = json.load(f)
    g = meta["global"]
    if g.get("core:datatype") != "ci16_le":
        raise ValueError(f"{meta_path}: datatype {g.get('core:datatype')}")
    raw = np.fromfile(meta_path[: -len(".sigmf-meta")] + ".sigmf-data", dtype="<i2").astype(np.float32)
    x = raw[0::2] + 1j * raw[1::2]
    cap = meta["captures"][0]
    return meta, x, float(g["core:sample_rate"]), float(cap["core:frequency"])


# ---------- the checks ----------

def board_ofdm(x, fs):
    """The board's OFDM test (fpv_ident.c), in floating point: coarse search on
    4-sample averages, then the best full-rate lag around the peak
    over the whole snapshot."""
    dec = 4
    m = len(x) // dec
    y = x[: m * dec].reshape(m, dec).mean(axis=1)
    y = y - y.mean()
    e = np.sum(np.abs(y) ** 2)
    lmax = min(1024, m // 3)
    lags = np.arange(6, lmax + 1)
    r = np.array([abs(np.vdot(y[L:], y[:-L])) / (e * (m - L) / m) for L in lags])
    med = np.median(r)
    best, bl = 0.0, 0
    for i in range(2, len(lags) - 1):
        if r[i] >= r[i - 1] and r[i] >= r[i + 1] and r[i] > best:
            best, bl = r[i], lags[i]
    found = bl and best >= 0.03 and best >= 4 * med and best >= med + 0.02
    # OFDM correlates at one lag only; a periodic signal also at multiples of its period.
    # Not checked at the known symbol lengths: a short Wi-Fi frame is mostly preamble,
    # whose 0.8 us training repeats make 1.6 us correlate half as much as 3.2 us.
    rl = dict(zip(lags.tolist(), r.tolist()))
    coarse = bl * dec / fs * 1e6
    known = any(abs(coarse - k) <= max(k / 33, dec / fs * 1e6) for k in (3.2, 6.4, 12.8, 66.667))
    for L in () if known else (bl // 2, bl // 3, bl * 2):
        if found and L - 1 in rl and L + 1 in rl and max(rl[L - 1], rl[L], rl[L + 1]) * 2 >= best:
            found = False
    tu = None
    cp = 0.0
    if found:
        xm = x - x.mean()
        bestf, blf = 0.0, 0
        for lf in range(bl * dec - 6, bl * dec + 7):
            if lf <= 0 or lf >= len(x) // 2:
                continue
            cnt = len(x) - lf
            a, b = xm[:cnt], xm[lf: lf + cnt]
            v = abs(np.vdot(b, a)) / np.sum(np.abs(a) ** 2)
            if v > bestf:
                bestf, blf = v, lf
        if blf not in (bl * dec - 6, bl * dec + 6):  # at the window's edge: no real peak (noise)
            tu, cp = blf / fs * 1e6, best  # the coarse correlation the test passed
    return dict(tu_us=tu, cp=cp, median=med, lags_us=lags * dec / fs * 1e6, r=r)


def welch(x, fs, nfft=1024):
    w = np.hanning(nfft)
    segs = [x[i: i + nfft] for i in range(0, len(x) - nfft + 1, nfft // 2)]
    p = np.mean([np.abs(np.fft.fft((s - s.mean()) * w)) ** 2 for s in segs], axis=0)
    p = np.fft.fftshift(p)
    f = np.fft.fftshift(np.fft.fftfreq(nfft, 1 / fs))
    p[nfft // 2] = np.nan  # DC: the receiver's own offset
    return f, 10 * np.log10(p + 1e-9)


def occupied(f, db, edge_hz):
    """-10 dB width around the strongest part near the centre (like the board)."""
    ok = np.abs(f) <= edge_hz
    floor = np.nanpercentile(db[ok], 20)
    near = np.abs(f) <= 6e6
    pk = np.nanargmax(np.where(near, db, -np.inf))
    if db[pk] - floor < 6:
        return None
    thr = max(db[pk] - 10, floor + 3)
    lo = hi = pk
    above = lambda i: ok[i] and not (db[i] < thr)  # NaN (DC) counts as above
    while lo > 0 and (above(lo - 1) or (lo > 1 and above(lo - 2))):
        lo -= 1
    while hi < len(f) - 1 and (above(hi + 1) or (hi < len(f) - 2 and above(hi + 2))):
        hi += 1
    return f[hi] - f[lo] + (f[1] - f[0]), (f[hi] + f[lo]) / 2, floor, db[pk]


def wifi_preambles(x, fs):
    """802.11 short training field: 0.8 us repeated ten times. Count places
    where the signal repeats itself 0.8 us later over 4 us, strongly."""
    if abs(fs - 20e6) > 1:
        return None
    lag, win = 16, 64
    c = x[lag:] * np.conj(x[:-lag])
    p = np.abs(x[lag:]) ** 2
    k = np.ones(win)
    num = np.abs(np.convolve(c, k, "valid"))
    den = np.convolve(p, k, "valid") + 1e-9
    m = num / den
    hits = np.flatnonzero(m > 0.85)
    if not len(hits):
        return 0
    return int(1 + np.sum(np.diff(hits) > 160))  # separate preambles at least 8 us apart


def envelope(x, fs, step_us=2.0):
    n = max(1, int(fs * step_us / 1e6))
    k = len(x) // n
    p = np.mean(np.abs(x[: k * n].reshape(k, n)) ** 2, axis=1)
    return np.arange(k) * step_us, 10 * np.log10(p + 1e-9)


# ---------- report ----------

def fig_png(fig):
    b = io.BytesIO()
    fig.savefig(b, format="png", dpi=90, bbox_inches="tight")
    import matplotlib.pyplot as plt
    plt.close(fig)
    return base64.b64encode(b.getvalue()).decode()


def analyse_file(meta_path):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    meta, x, fs, fc = load(meta_path)
    g = meta["global"]
    rows = []
    f, db = welch(x, fs)
    occ = occupied(f, db, min(fs / 2 * 0.9, 36e6))
    rows.append(("Snapshot", f"{len(x)} samples at {fs / 1e6:g} MS/s = {len(x) / fs * 1e6:.0f} us, "
                             f"tuned {fc / 1e6:.0f} MHz"))
    if occ:
        bw, cen, floor, pk = occ
        rows.append(("Occupied (-10 dB)", f"{bw / 1e6:.1f} MHz, centre {cen / 1e6:+.2f} MHz, "
                                          f"{pk - floor:.0f} dB over the floor"))
    else:
        rows.append(("Occupied (-10 dB)", "no clear signal"))
    figs = []
    fig, ax = plt.subplots(figsize=(7, 2.6))
    ax.plot((fc + f) / 1e6, db, lw=0.8)
    ax.set_xlabel("MHz")
    ax.set_ylabel("dB")
    ax.set_title("Spectrum")
    ax.grid(alpha=0.3)
    figs.append(fig_png(fig))
    # spectrogram
    nfft = 128 if fs <= 20e6 else 256
    hop = nfft // 2
    seg = np.array([x[i: i + nfft] * np.hanning(nfft) for i in range(0, len(x) - nfft, hop)])
    S = 10 * np.log10(np.abs(np.fft.fftshift(np.fft.fft(seg, axis=1), axes=1)) ** 2 + 1e-9)
    fig, ax = plt.subplots(figsize=(7, 2.6))
    ax.imshow(S.T, aspect="auto", origin="lower", cmap="viridis",
              extent=[0, len(x) / fs * 1e6, (fc - fs / 2) / 1e6, (fc + fs / 2) / 1e6],
              vmin=np.percentile(S, 20), vmax=np.percentile(S, 99.5))
    ax.set_xlabel("us")
    ax.set_ylabel("MHz")
    ax.set_title("Spectrogram")
    figs.append(fig_png(fig))
    t, env = envelope(x, fs)
    duty = np.mean(env > np.percentile(env, 10) + 6) * 100
    rows.append(("Power over time", f"{duty:.0f}% of 2 us steps more than 6 dB above the quietest"))
    fig, ax = plt.subplots(figsize=(7, 2.0))
    ax.plot(t, env, lw=0.8)
    ax.set_xlabel("us")
    ax.set_ylabel("dB")
    ax.set_title("Power over time")
    ax.grid(alpha=0.3)
    figs.append(fig_png(fig))
    if fs <= 20e6 + 1:
        o = board_ofdm(x, fs)
        if o["tu_us"]:
            name = next((v for k, v in KNOWN_SYMBOLS_US.items() if abs(k - o["tu_us"]) <= 0.07 * k), "unknown family")  # weak frames refine +-7%
            rows.append(("OFDM (cyclic prefix)", f"symbol {o['tu_us']:.2f} us, correlation {o['cp']:.3f} "
                                                 f"(median {o['median']:.3f}): {name}"))
        else:
            rows.append(("OFDM (cyclic prefix)", f"none found (median correlation {o['median']:.3f})"))
        fig, ax = plt.subplots(figsize=(7, 2.2))
        ax.plot(o["lags_us"], o["r"], lw=0.8)
        for k in KNOWN_SYMBOLS_US:
            ax.axvline(k, color="r", alpha=0.3, lw=0.8)
        ax.set_xscale("log")
        ax.set_xlabel("lag, us (red: known OFDM symbol lengths)")
        ax.set_ylabel("|corr|")
        ax.set_title("Self-correlation (board's OFDM test)")
        ax.grid(alpha=0.3)
        figs.append(fig_png(fig))
        pre = wifi_preambles(x, fs)
        rows.append(("Wi-Fi preambles", f"{pre} found in this snapshot" if pre is not None else "-"))
    return meta, rows, figs


def board_rows(meta):
    g = meta["global"]
    rows = [("Board", g.get("core:description", ""))]
    idn = g.get("espsdr:ident")
    if idn:
        wifi = {0: "not checked", 1: "no Wi-Fi frames", 2: "only weak Wi-Fi frames", 3: "Wi-Fi network",
                4: "Wi-Fi frames, no beacons", 5: "OpenIPC (wfb-ng) frames", 6: "no Wi-Fi channel here"}
        rows.append(("Board: Wi-Fi listen", f"{wifi.get(idn.get('wifi'), idn.get('wifi'))}; "
                                            f"{idn.get('wifi_frames')} frames, {idn.get('wifi_beacons')} beacons, "
                                            f"best {idn.get('wifi_rssi_dbm')} dBm on channel {idn.get('wifi_channel')}"
                                            + (f", network \"{idn.get('ssid')}\"" if idn.get('ssid') else "")))
    t = meta["captures"][0].get("core:datetime")
    if t:
        rows.append(("Time (UTC)", t))
    loc = g.get("core:geolocation")
    if loc:
        lon, lat = loc["coordinates"][:2]
        rows.append(("Board position", f"{lat:.6f}, {lon:.6f} (+-{g.get('espsdr:position_accuracy_m', '?')} m)"))
    return rows


def report(paths, out):
    groups = {}
    for p in sorted(paths):
        base = os.path.basename(p)[: -len(".sigmf-meta")]
        key = base.rsplit("_", 2)[0]  # b00042_0007_A4_5805 (without rate and index)
        groups.setdefault(key, []).append(p)
    parts = ["<!doctype html><meta charset=utf-8><title>FPV IQ report</title>",
             "<style>body{font:14px system-ui;margin:16px;max-width:900px}table{border-collapse:collapse}"
             "td{padding:2px 8px;vertical-align:top}td:first-child{color:#666;white-space:nowrap}"
             "img{max-width:100%}h2{margin-top:32px;border-top:1px solid #ccc;padding-top:12px}</style>",
             f"<h1>FPV IQ report</h1><p>{len(paths)} snapshots in {len(groups)} identifications.</p>"]
    for key, files in groups.items():
        parts.append(f"<h2>{html.escape(key)}</h2>")
        for i, p in enumerate(files):
            try:
                meta, rows, figs = analyse_file(p)
            except Exception as e:  # one bad file must not stop the report
                parts.append(f"<p>{html.escape(os.path.basename(p))}: {html.escape(str(e))}</p>")
                continue
            if i == 0:
                parts.append("<table>" + "".join(f"<tr><td>{html.escape(a)}</td><td>{html.escape(str(b))}</td></tr>"
                                                 for a, b in board_rows(meta)) + "</table>")
            parts.append(f"<h3>{html.escape(os.path.basename(p))}</h3><table>")
            parts += [f"<tr><td>{html.escape(a)}</td><td>{html.escape(b)}</td></tr>" for a, b in rows]
            parts.append("</table>")
            parts += [f'<img src="data:image/png;base64,{f}">' for f in figs]
    with open(out, "w", encoding="utf-8") as f:
        f.write("\n".join(parts))
    print(f"wrote {out}")


# ---------- self test ----------

def resample(s0, f0, fs, n):
    """FFT resampling of a whole record from f0 to fs, n output samples."""
    m = len(s0)
    S = np.fft.fft(s0)
    N = int(round(m * fs / f0))
    S2 = np.zeros(N, complex)
    h = min(m, N) // 2
    S2[:h], S2[-h:] = S[:h], S[-h:]
    return (np.fft.ifft(S2) * N / m)[:n]


def synth(kind, fs=20e6, n=16380, snr_db=12, seed=1):
    rng = np.random.default_rng(seed)

    def ofdm(nfft, ncp, used, total):
        out = []
        while sum(len(s) for s in out) < total:
            X = np.zeros(nfft, complex)
            k = np.r_[1: used // 2 + 1, nfft - used // 2: nfft]
            X[k] = (rng.choice([-1, 1], len(k)) + 1j * rng.choice([-1, 1], len(k))) / np.sqrt(2)
            s = np.fft.ifft(X) * np.sqrt(nfft)
            out.append(np.r_[s[-ncp:], s])
        return np.concatenate(out)[:total]

    if kind == "wifi":  # 64-point at 20 MS/s, CP 16
        s = resample(ofdm(64, 16, 52, int(n * 20e6 / fs) + 64), 20e6, fs, n)
    elif kind == "lte":  # 1024-point at 15.36 MS/s, normal CP 72
        s = resample(ofdm(1024, 72, 600, int(n * 15.36e6 / fs) + 64), 15.36e6, fs, n)
    elif kind == "noise":
        s = np.zeros(n, complex)
    elif kind == "fm":
        s = np.exp(1j * np.cumsum(2 * np.pi * 3e6 / fs * np.sin(2 * np.pi * 15625 * np.arange(n) / fs)))
    else:
        raise ValueError(kind)
    p = np.mean(np.abs(s) ** 2) or 1
    noise = (rng.normal(size=n) + 1j * rng.normal(size=n)) / np.sqrt(2) * np.sqrt(p / 10 ** (snr_db / 10))
    x = s + noise
    x = x / np.max(np.abs(x)) * 300  # 10-bit receiver, some headroom
    return np.round(x.real) + 1j * np.round(x.imag)


def selftest():
    ok = True
    for kind, want in [("wifi", 3.2), ("lte", 66.67), ("noise", None), ("fm", None)]:
        for snr in (3, 12):
            o = board_ofdm(synth(kind, snr_db=snr), 20e6)
            got = o["tu_us"]
            good = (got is None) if want is None else (got is not None and abs(got - want) < 0.05 * want)
            # LTE's prefix is 7% of the symbol: at 3 dB one 0.8 ms snapshot is not enough (a known limit)
            limit = kind == "lte" and snr < 6
            ok &= good or limit
            print(f"{kind:5s} snr {snr:2d} dB: symbol {got and round(got, 2)} us, corr {o['cp']:.3f}, "
                  f"median {o['median']:.3f} {'OK' if good else 'missed (known limit)' if limit else 'FAIL'}")
    x = synth("wifi", fs=80e6, snr_db=20)
    f, db = welch(x, 80e6)
    occ = occupied(f, db, 36e6)
    good = occ is not None and 15e6 < occ[0] < 19e6
    ok &= good
    print(f"wifi at 80 MS/s: occupied {occ and round(occ[0] / 1e6, 2)} MHz {'OK' if good else 'FAIL'}")
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("folder", nargs="?", help="folder with .sigmf-meta/.sigmf-data files (SD card iq/)")
    ap.add_argument("--out", help="HTML file (default: report.html in the folder)")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        sys.exit(0 if selftest() else 1)
    if not a.folder:
        ap.error("folder needed")
    paths = glob.glob(os.path.join(a.folder, "*.sigmf-meta"))
    if not paths:
        sys.exit(f"no .sigmf-meta files in {a.folder}")
    report(paths, a.out or os.path.join(a.folder, "report.html"))


if __name__ == "__main__":
    main()
