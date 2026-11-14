"""Independent test signals for main/cyd/fpv_dsp.c, written as "FPVS" snapshot
records for `fpv_host file`.

    python lab/fpv_synth.py pal  out.bin [snr_db]   PAL video from a rendered picture
    python lab/fpv_synth.py ofdm out.bin            continuous wideband OFDM (digital video link)
    python lab/fpv_synth.py wifi out.bin            bursty 20 MHz OFDM (Wi-Fi traffic)
    python lab/fpv_synth.py cw   out.bin            unmodulated carrier

Unlike the C simulator, the PAL signal here is built with numpy from ITU-R
BT.470 timings, band-limited to 5 MHz video, FM-modulated, filtered to the
receiver's 20 MHz and quantised to 10 bits like the ESP32-C5 dump.
Needs numpy, scipy and Pillow.
"""
import struct
import sys

import numpy as np
from scipy import signal

FS = 20_000_000
N = 16380


def picture(rows=576, cols=1040):
    from PIL import Image, ImageDraw

    im = Image.new("L", (cols, rows), 40)
    d = ImageDraw.Draw(im)
    for k in range(8):
        d.rectangle([k * cols // 8, 0, (k + 1) * cols // 8, rows // 3], fill=255 - 32 * k)
    d.ellipse([cols // 2 - 200, rows // 2 - 150, cols // 2 + 200, rows // 2 + 150], outline=255, width=16)
    d.rectangle([60, rows * 2 // 3, cols - 60, rows - 40], fill=200)
    for k in range(6):
        d.rectangle([100 + k * 150, rows * 2 // 3 + 30, 160 + k * 150, rows - 70], fill=20)
    return np.asarray(im, dtype=np.float64) / 255.0


def pal_composite(t, img):
    """Composite level (V: -0.3 sync, 0 blank, 0.7 white) at times t (s)."""
    L = 64e-6
    tf = np.mod(t, 625 * L)
    hl = np.floor(tf / (L / 2)).astype(int)  # half-line 0..1249
    pos = tf - hl * (L / 2)
    line = hl // 2
    pl = tf - line * L
    v = np.zeros_like(t)
    h = np.where(hl >= 625, hl - 625, hl)
    broad = h < 5
    eq = ((h >= 5) & (h < 10)) | (h >= 620)
    normal = ~broad & ~eq
    v[broad & (pos < L / 2 - 4.7e-6)] = -0.3
    v[eq & (pos < 2.35e-6)] = -0.3
    v[normal & (pl < 4.7e-6)] = -0.3
    act = normal & (pl >= 10.5e-6) & (pl < 62.5e-6)
    f1 = (line >= 22) & (line < 310)
    f2 = (line >= 335) & (line < 623)
    row = np.where(f1, (line - 22) * 2, (line - 335) * 2 + 1)
    sel = act & (f1 | f2)
    col = ((pl[sel] - 10.5e-6) / 52e-6 * img.shape[1]).astype(int)
    v[sel] = 0.7 * img[row[sel], np.clip(col, 0, img.shape[1] - 1)]
    return v


def quantise(z, scale):
    z = z * scale
    i = np.clip(np.round(z.real), -512, 511).astype(np.int64)
    q = np.clip(np.round(z.imag), -512, 511).astype(np.int64)
    return ((i & 0x3FF) | (((-q) & 0x3FF) << 10)).astype(np.uint32)


def ofdm(n, rng, bw=18e6):
    nf = 1 << int(np.ceil(np.log2(n * 2)))
    spec = np.zeros(nf, complex)
    k = int(bw / 2 / FS * nf)
    spec[1 : k + 1] = rng.normal(size=k) + 1j * rng.normal(size=k)
    spec[-k:] = rng.normal(size=k) + 1j * rng.normal(size=k)
    x = np.fft.ifft(spec)[:n]
    return x / np.sqrt(np.mean(np.abs(x) ** 2))


def main():
    kind, out = sys.argv[1], sys.argv[2]
    snr = float(sys.argv[3]) if len(sys.argv) > 3 else 20.0
    rng = np.random.default_rng(7)
    lp_video = signal.butter(4, 5e6, fs=4 * FS, output="sos")
    lp_rx = signal.butter(5, 9e6, fs=FS, output="sos")
    img = picture() if kind == "pal" else None
    t = 1000.0
    with open(out, "wb") as f:
        for k in range(200):
            t += rng.uniform(0.004, 0.04)
            if kind == "pal":
                tt = t + np.arange(4 * N + 400) / (4 * FS)  # 80 MS/s, then decimate
                v = signal.sosfilt(lp_video, pal_composite(tt, img))
                fdev = 0.7e6 + 8e6 * v  # Hz: carrier 0.7 MHz off the LO
                z = np.exp(2j * np.pi * np.cumsum(fdev) / (4 * FS) + 2j * np.pi * rng.uniform())
                z = z[400::4][:N]
            elif kind == "ofdm":
                z = ofdm(N, rng)
            elif kind == "wifi":
                z = ofdm(N, rng, 17e6)
                gate = np.zeros(N)
                p = 0
                while p < N:  # frames of 40-300 us with 30-400 us gaps
                    p += int(rng.uniform(30e-6, 400e-6) * FS)
                    ln = int(rng.uniform(40e-6, 300e-6) * FS)
                    gate[p : p + ln] = 1
                    p += ln
                z = z * gate
            else:
                z = np.exp(2j * np.pi * 1.3e6 * np.arange(N) / FS)
            noise = (rng.normal(size=N) + 1j * rng.normal(size=N)) / np.sqrt(2) * 10 ** (-snr / 20)
            z = signal.sosfilt(lp_rx, z + noise)
            words = quantise(z, 180)
            t0_ps = int(round(t * 1e12)) + int(rng.uniform(-8e6, 8e6))  # capture-time error +-8 us
            f.write(b"FPVS" + struct.pack("<qII", t0_ps, N, FS) + words.tobytes())
    print("wrote", out)


if __name__ == "__main__":
    main()
