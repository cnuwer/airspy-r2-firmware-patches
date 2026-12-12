#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
adc_headroom.py - how close an Airspy R2/Mini capture gets to ADC full scale.

Capture raw, unpacked samples with airspy_rx, then analyse them:

    airspy_rx -r capture.raw -t 5 -p 0 -a 20000000 -f 1090 -g 19 -n 40000000
    python3 adc_headroom.py capture.raw

(-t 5 = raw ADC words, -p 0 = unpacked 16-bit words. In raw mode airspy_rx
counts -n in 12-bit samples, so -n 40000000 writes 30M 16-bit samples:
1.5 s at 20 MSPS.)

Each word holds one 12-bit ADC code, 0..4095, centred on 2048. The script
reports the peak and RMS level in dBFS, how many samples sit on the rails
(0 or 4095, i.e. clipped), and how many 8192-sample blocks contain a clipped
sample. With 16-bit transfers a firmware DMA block is also 8192 samples, so
that last number is directly comparable to the "clip hi/lo" counters from
airspy_stats for the same capture.

Plain Python 3, no extra packages.
"""

import argparse
import math
import os
import sys
from array import array
from collections import Counter

FULL_SCALE = 2048          # codes from centre to rail
BLOCK = 8192               # samples per firmware DMA block (unpacked)


def load(path, max_samples):
    data = array("H")
    size = os.path.getsize(path)
    count = size // 2
    if max_samples:
        count = min(count, max_samples)
    with open(path, "rb") as f:
        data.fromfile(f, count)
    if sys.byteorder != "little":
        data.byteswap()
    return data


def dbfs(level):
    return 20.0 * math.log10(level / FULL_SCALE) if level > 0 else float("-inf")


def main():
    ap = argparse.ArgumentParser(description="ADC headroom of a raw Airspy capture")
    ap.add_argument("file", help="raw capture from airspy_rx -t 5 -p 0")
    ap.add_argument("-r", "--rate", type=float, default=20e6,
                    help="ADC sample rate in samples/s (default 20e6)")
    ap.add_argument("-m", "--max-samples", type=int, default=0,
                    help="only read this many samples")
    args = ap.parse_args()

    data = load(args.file, args.max_samples)
    n = len(data)
    if n < BLOCK:
        sys.exit("Capture too short: %d samples" % n)

    # Words should be plain 12-bit codes; anything above 4095 means the file
    # is not an unpacked raw capture (wrong -t or -p).
    hist = Counter(data)
    high_bits = sum(c for code, c in hist.items() if code > 4095)
    if high_bits > n // 100:
        sys.exit("%d of %d words are above 4095: this is not an unpacked raw "
                 "capture. Record with -t 5 -p 0." % (high_bits, n))

    codes = {code & 0x0FFF: 0 for code in hist}
    for code, c in hist.items():
        codes[code & 0x0FFF] += c

    lo, hi = min(codes), max(codes)
    total = sum(codes.values())
    mean = sum(code * c for code, c in codes.items()) / total
    dc = mean - FULL_SCALE
    rms = math.sqrt(sum(((code - mean) ** 2) * c for code, c in codes.items()) / total)
    peak = max(hi - FULL_SCALE, FULL_SCALE - lo)

    # Peak percentiles of |code - centre| from the histogram
    mags = Counter()
    for code, c in codes.items():
        mags[abs(code - FULL_SCALE)] += c
    def percentile(p):
        target = total * p
        run = 0
        for m in sorted(mags):
            run += mags[m]
            if run >= target:
                return m
        return max(mags)
    p999, p99999 = percentile(0.999), percentile(0.99999)

    rail_hi, rail_lo = codes.get(4095, 0), codes.get(0, 0)

    # Blocks (same size as the firmware's DMA blocks) holding a rail sample
    blocks = n // BLOCK
    blk_hi = blk_lo = 0
    for i in range(blocks):
        blk = data[i * BLOCK:(i + 1) * BLOCK]
        if 4095 in blk:
            blk_hi += 1
        if 0 in blk:
            blk_lo += 1

    print("File: %s" % args.file)
    print("Samples: %s (%.2f s at %.0f MSPS)" % (format(n, ","), n / args.rate, args.rate / 1e6))
    if high_bits:
        print("Note: %d words had bits above 12 set (ignored)" % high_bits)
    print()
    print("Code range:    %d .. %d   (rails are 0 and 4095)" % (lo, hi))
    print("Peak:          %5.1f dBFS  (%3.0f%% of full scale)" % (dbfs(peak), 100.0 * peak / FULL_SCALE))
    print("99.999%% peak:  %5.1f dBFS" % dbfs(p99999))
    print("99.9%% peak:    %5.1f dBFS" % dbfs(p999))
    print("RMS:           %5.1f dBFS" % dbfs(rms))
    print("DC offset:     %+.1f codes" % dc)
    print()
    print("Samples on the rails:   high %d, low %d" % (rail_hi, rail_lo))
    print("8192-sample blocks with a rail sample: high %d, low %d (of %d)" % (blk_hi, blk_lo, blocks))
    print()
    if rail_hi or rail_lo:
        print("Verdict: the ADC clipped. Compare the block counts above with")
        print("airspy_stats 'clip hi/lo' for the same capture: if those stayed")
        print("at 0, the firmware's ADC range flags do not work.")
    else:
        print("Verdict: no clipping. Headroom to full scale: %.1f dB." % -dbfs(peak))


if __name__ == "__main__":
    main()
