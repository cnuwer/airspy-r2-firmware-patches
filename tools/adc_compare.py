#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
adc_compare.py - compare raw Airspy captures taken with different ADC settings.

Made for the ADC bias current (CRS) A/B test: capture the same input with
each setting (crs_ab.sh does it), then

    python3 adc_compare.py -r 24e6 crs0_r1.raw crs1_r1.raw crs0_r2.raw crs1_r2.raw

For each file it reports:
  RMS          total signal + noise at the ADC, dBFS (from the code histogram)
  DC           offset from mid-scale, in codes
  DNL excess   code-width unevenness beyond counting noise, in LSB rms
               (approximate, reads about 10% high; needs a wide histogram:
               RMS above about 20 codes)
  missing      codes that never occur inside the well-populated range
  floor q10    quietest 10% of spectrum bins, dBFS per bin (numpy only)
  floor med    median spectrum bin, dBFS per bin (numpy only)
  spurs        strongest narrow peaks >= 10 dB above the median floor

If the file names contain "crs<N>", files are grouped by N and each group is
compared with the first one, using the spread between repeats of the same
setting as the measurement noise.

Accepts unpacked (airspy_rx -t 5 -p 0) and packed (-t 5 -p 1) raw files and
tells them apart by itself. Plain Python 3 works; with numpy installed it is
much faster and adds the spectrum.
"""

import argparse
import math
import os
import re
import sys
from array import array
from collections import Counter

try:
    import numpy as np
except ImportError:  # plain Python fallback
    np = None

FULL_SCALE = 2048           # codes from mid-scale to the rails
NCODES = 4096
SEG = 8192                  # spectrum segment (one unpacked USB block)
DNL_HALF_WINDOW = 9         # neighbours on each side for the local reference
DNL_MIN_COUNT = 1000        # codes need this many hits to enter the DNL estimate


# ---------------------------------------------------------------- loading

def detect_packed(path):
    """Unpacked files only hold 12-bit codes, so no 16-bit word exceeds 4095."""
    with open(path, "rb") as f:
        head = f.read(3 * 1024 * 1024)
    words = array("H")
    words.frombytes(head[: len(head) // 2 * 2])
    if sys.byteorder != "little":
        words.byteswap()
    if not words:
        sys.exit("%s is empty" % path)
    big = sum(1 for w in words if w > 4095)
    return big > len(words) * 0.05


def unpack_numpy(w):
    """Same bit layout as unpack_samples() in libairspy: 3 words -> 8 samples."""
    w = w[: len(w) // 3 * 3].reshape(-1, 3)
    a, b, c = w[:, 0], w[:, 1], w[:, 2]
    out = np.empty((len(w), 8), dtype=np.uint16)
    out[:, 0] = (a >> 20) & 0xFFF
    out[:, 1] = (a >> 8) & 0xFFF
    out[:, 2] = ((a & 0xFF) << 4) | ((b >> 28) & 0xF)
    out[:, 3] = (b >> 16) & 0xFFF
    out[:, 4] = (b >> 4) & 0xFFF
    out[:, 5] = ((b & 0xF) << 8) | ((c >> 24) & 0xFF)
    out[:, 6] = (c >> 12) & 0xFFF
    out[:, 7] = c & 0xFFF
    return out.ravel()


def load_numpy(path, packed, skip, count):
    if packed:
        skip_words = skip // 8 * 3
        n_words = count // 8 * 3 if count else -1
        w = np.fromfile(path, dtype="<u4", count=n_words, offset=skip_words * 4)
        return unpack_numpy(w)
    x = np.fromfile(path, dtype="<u2", count=count if count else -1, offset=skip * 2)
    return x


def histogram_python(path, packed, skip, count):
    """Code histogram without numpy, read in chunks to keep memory small."""
    hist = Counter()
    chunk_samples = 8 * 400000
    done = 0
    with open(path, "rb") as f:
        if packed:
            f.seek(skip // 8 * 12)
        else:
            f.seek(skip * 2)
        while not count or done < count:
            want = chunk_samples if not count else min(chunk_samples, count - done)
            if packed:
                want = max(8, want // 8 * 8)
                raw = f.read(want // 8 * 12)
                raw = raw[: len(raw) // 12 * 12]
                if not raw:
                    break
                w = array("I")
                w.frombytes(raw)
                if sys.byteorder != "little":
                    w.byteswap()
                a, b, c = w[0::3], w[1::3], w[2::3]
                hist.update((x >> 20) & 0xFFF for x in a)
                hist.update((x >> 8) & 0xFFF for x in a)
                hist.update(((x & 0xFF) << 4) | ((y >> 28) & 0xF) for x, y in zip(a, b))
                hist.update((y >> 16) & 0xFFF for y in b)
                hist.update((y >> 4) & 0xFFF for y in b)
                hist.update(((y & 0xF) << 8) | ((z >> 24) & 0xFF) for y, z in zip(b, c))
                hist.update((z >> 12) & 0xFFF for z in c)
                hist.update(z & 0xFFF for z in c)
                done += len(a) * 8
            else:
                raw = f.read(want * 2)
                raw = raw[: len(raw) // 2 * 2]
                if not raw:
                    break
                w = array("H")
                w.frombytes(raw)
                if sys.byteorder != "little":
                    w.byteswap()
                hist.update(w)
                done += len(w)
    return [hist.get(i, 0) for i in range(max(NCODES, max(hist) + 1 if hist else 0))]


# ---------------------------------------------------------------- metrics

def dbfs(level):
    return 20.0 * math.log10(level / FULL_SCALE) if level > 0 else float("-inf")


def hist_metrics(h):
    n = sum(h)
    if any(h[NCODES:]):
        return None  # words above 4095: wrong format
    mean = sum(i * c for i, c in enumerate(h)) / n
    var = sum((i - mean) ** 2 * c for i, c in enumerate(h)) / n
    lo = next(i for i, c in enumerate(h) if c)
    hi = max(i for i, c in enumerate(h) if c)
    m = {"n": n, "rms_db": dbfs(math.sqrt(var)), "rms_codes": math.sqrt(var),
         "dc": mean - 2048.0, "lo": lo, "hi": hi}
    m.update(dnl_metrics(h))
    return m


def dnl_metrics(h):
    """
    Differential non-linearity from the code histogram of a broad, smooth input.
    Each code's count is compared with a quadratic fit through codes 2..9
    away on each side, so the slope and curvature of the input distribution
    cancel. The code itself and its two direct neighbours are left out: they
    share its edges, so their errors mirror its own. What is left is
    code-width error plus counting noise; the counting noise is known
    (Poisson) and subtracted.
    """
    m = DNL_HALF_WINDOW
    ks = [k for k in range(-m, m + 1) if abs(k) >= 2]
    s0 = float(len(ks))
    s2 = float(sum(k * k for k in ks))
    s4 = float(sum(k ** 4 for k in ks))
    den = s0 * s4 - s2 * s2
    weights = [(s4 - k * k * s2) / den for k in ks]
    # Counting noise of the code itself plus that of its reference
    noise_gain = 1.0 + sum(w * w for w in weights)

    dnl = []
    poisson = []
    missing = 0
    for i in range(m, NCODES - m):
        ref = sum(w * h[i + k] for w, k in zip(weights, ks))
        if ref < DNL_MIN_COUNT:
            continue
        if h[i] == 0:
            missing += 1
        dnl.append(h[i] / ref - 1.0)
        poisson.append(noise_gain / ref)
    if len(dnl) < 4 * m:
        return {"dnl_codes": len(dnl), "dnl_rms": None, "dnl_excess": None,
                "dnl_max": None, "missing": missing}
    rms = math.sqrt(sum(d * d for d in dnl) / len(dnl))
    noise = math.sqrt(sum(poisson) / len(poisson))
    return {"dnl_codes": len(dnl), "dnl_rms": rms,
            "dnl_excess": math.sqrt(max(0.0, rms * rms - noise * noise)),
            "dnl_max": max(abs(d) for d in dnl), "missing": missing}


def spectrum_metrics(x, rate):
    """Welch average over SEG-sample segments, levels in dBFS per bin."""
    nseg = min(len(x) // SEG, 2048)
    if nseg < 4:
        return {}
    seg = x[: nseg * SEG].astype(np.float32).reshape(nseg, SEG)
    seg -= seg.mean()
    win = np.hanning(SEG).astype(np.float32)
    acc = np.zeros(SEG // 2 + 1)
    for start in range(0, nseg, 64):
        spec = np.fft.rfft(seg[start:start + 64] * win, axis=1)
        acc += (np.abs(spec) ** 2).sum(axis=0)
    power = acc / nseg
    # A full-scale sine (amplitude 2048) through a Hann window peaks at 2048*SEG/4
    ref = (FULL_SCALE * SEG / 4.0) ** 2
    level = 10.0 * np.log10(np.maximum(power, 1e-30) / ref)
    edge = SEG // 200
    band = level[edge: len(level) - edge]
    floor_med = float(np.median(band))
    floor_q10 = float(np.percentile(band, 10))

    spurs = []
    above = level > floor_med + 10.0
    for k in range(edge, len(level) - edge):
        if above[k] and level[k] >= level[k - 3:k + 4].max():
            spurs.append((float(level[k]), k * rate / SEG / 1e6))
    spurs.sort(reverse=True)
    return {"floor_med": floor_med, "floor_q10": floor_q10, "spurs": spurs[:5]}


def analyse(path, rate, skip_s, max_samples, fmt, want_spectrum):
    packed = detect_packed(path) if fmt == "auto" else (fmt == "packed")
    skip = int(rate * skip_s)
    if np is not None:
        x = load_numpy(path, packed, skip, max_samples)
        if len(x) == 0:
            sys.exit("%s: no samples after skipping %.2f s" % (path, skip_s))
        h = np.bincount(x, minlength=NCODES).tolist()
    else:
        x = None
        h = histogram_python(path, packed, skip, max_samples)
    m = hist_metrics(h)
    if m is None:
        sys.exit("%s: words above 4095 - not a raw Airspy capture (use airspy_rx -t 5)" % path)
    m["packed"] = packed
    m["name"] = os.path.basename(path)
    if want_spectrum and x is not None:
        m.update(spectrum_metrics(x, rate))
    return m


# ---------------------------------------------------------------- report

def fmt_val(v, spec):
    return "-" if v is None else format(v, spec)


ROWS = [
    ("samples", lambda m: "%.1fM" % (m["n"] / 1e6)),
    ("format", lambda m: "packed" if m["packed"] else "16-bit"),
    ("code range", lambda m: "%d..%d" % (m["lo"], m["hi"])),
    ("RMS dBFS", lambda m: fmt_val(m["rms_db"], ".2f")),
    ("RMS codes", lambda m: fmt_val(m["rms_codes"], ".1f")),
    ("DC codes", lambda m: fmt_val(m["dc"], "+.2f")),
    ("DNL codes", lambda m: "%d" % m["dnl_codes"]),
    ("DNL excess", lambda m: fmt_val(m["dnl_excess"], ".4f")),
    ("DNL max", lambda m: fmt_val(m["dnl_max"], ".3f")),
    ("missing", lambda m: "%d" % m["missing"]),
    ("floor q10", lambda m: fmt_val(m.get("floor_q10"), ".2f")),
    ("floor med", lambda m: fmt_val(m.get("floor_med"), ".2f")),
]


def print_table(results):
    width = max(12, max(len(m["name"]) for m in results) + 2)
    print("%-12s" % "" + "".join("%*s" % (width, m["name"]) for m in results))
    for label, get in ROWS:
        print("%-12s" % label + "".join("%*s" % (width, get(m)) for m in results))
    if any(m.get("spurs") for m in results):
        print("\nStrongest spurs (dBFS @ MHz):")
        for m in results:
            spurs = ", ".join("%.1f @ %.3f" % s for s in m.get("spurs", [])) or "none"
            print("  %s: %s" % (m["name"], spurs))


# Metrics compared between groups:
# key, label, number format, unit, smallest difference that matters in practice
COMPARE = [
    ("rms_db", "RMS", "%+.2f", "dB", 0.10),
    ("floor_q10", "quiet floor", "%+.2f", "dB", 0.20),
    ("floor_med", "median floor", "%+.2f", "dB", 0.20),
    ("dnl_excess", "DNL excess", "%+.3f", "LSB", 0.01),
    ("missing", "missing codes", "%+.0f", "", 1),
]


def compare_groups(results):
    groups = {}
    order = []
    for m in results:
        g = re.search(r"crs(\d)", m["name"])
        if not g:
            continue
        key = int(g.group(1))
        if key not in groups:
            groups[key] = []
            order.append(key)
        groups[key].append(m)
    if len(order) < 2:
        return

    base = order[0]
    print("\nChange from CRS %d (mean of each setting; spread = largest range "
          "between repeats of one setting)." % base)
    repeats = any(len(groups[g]) >= 2 for g in order)
    if repeats:
        print("same = within the spread, tiny = real but too small to matter, "
              "real = worth acting on")
    for key, label, num, unit, floor in COMPARE:
        vals = {g: [m.get(key) for m in groups[g]] for g in order}
        if any(v is None for g in order for v in vals[g]):
            continue
        spread = max(max(v) - min(v) for v in vals.values())
        mean = {g: sum(v) / len(v) for g, v in vals.items()}
        parts = []
        for g in order[1:]:
            d = mean[g] - mean[base]
            if not repeats:
                verdict = "no repeats"
            elif abs(d) <= 2 * spread:
                verdict = "same"
            elif abs(d) < floor:
                verdict = "tiny"
            else:
                verdict = "real"
            parts.append(("CRS %d " + num + " %s (%s)") % (g, d, unit, verdict))
        print("  %-14s %s   spread %s" % (label, "; ".join(parts), (num.replace("+", "") % spread) + " " + unit))
    if not repeats:
        print("  One capture per setting, so there is no spread to judge these by: "
              "repeat each setting at least twice.")


def main():
    ap = argparse.ArgumentParser(description="Compare raw Airspy captures (ADC A/B tests)")
    ap.add_argument("files", nargs="+", help="raw captures (airspy_rx -t 5, -p 0 or 1)")
    ap.add_argument("-r", "--rate", type=float, default=20e6,
                    help="ADC sample rate in samples/s (default 20e6)")
    ap.add_argument("-s", "--skip", type=float, default=0.1,
                    help="seconds to skip at the start of each file (default 0.1)")
    ap.add_argument("-m", "--max-samples", type=int, default=48000000,
                    help="samples to read per file after the skip (default 48M, 0 = all)")
    ap.add_argument("--format", choices=("auto", "packed", "unpacked"), default="auto")
    ap.add_argument("--no-spectrum", action="store_true", help="skip the spectrum (faster)")
    args = ap.parse_args()

    if np is None:
        print("numpy not found: histogram metrics only, and slower "
              "(pip3 install numpy adds the spectrum).\n")

    results = []
    for path in args.files:
        sys.stderr.write("reading %s...\n" % path)
        results.append(analyse(path, args.rate, args.skip, args.max_samples,
                               args.format, not args.no_spectrum))
    print_table(results)
    compare_groups(results)

    narrow = [m["name"] for m in results if m["dnl_excess"] is None]
    if narrow:
        print("\nDNL not measured for %s: the histogram is too narrow. Use more "
              "gain or an antenna so RMS is above about 20 codes." % ", ".join(narrow))


if __name__ == "__main__":
    main()
