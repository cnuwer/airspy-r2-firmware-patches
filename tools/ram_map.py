#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Show how a built Airspy firmware uses each RAM bank of the LPC4370.

Usage:
  python3 ram_map.py FW_DIR

FW_DIR is the built airspyone_firmware tree. The script reads
airspy_rom_to_ram/airspy_rom_to_ram.elf (main core) and
airspy_m0/airspy_m0.elf (USB core), and takes the fixed buffers from the
sources: the linker script's reserved areas, the ADC DMA ring (adchs.h),
and, with the enhancement patches, the send ring (one block, or two halves
with patch 0006) and the staging buffer (airspy_stats.h). No packages needed: the ELF files are read directly.

build-airspy-fw.sh runs it after every build.
"""

import os
import re
import struct
import sys

KIB = 1024

# LPC4370 RAM banks. Each bank has its own port on the bus matrix (the M0SUB
# bank sits behind a bridge), so two bus masters only wait for each other
# when they use the same bank.
BANKS = [
    ("Local SRAM 1", 0x10000000, 128 * KIB),
    ("Local SRAM 2", 0x10080000, 72 * KIB),
    ("M0SUB SRAM", 0x18000000, 18 * KIB),
    ("AHB SRAM 0", 0x20000000, 32 * KIB),
    ("AHB SRAM 1", 0x20008000, 16 * KIB),
    ("AHB SRAM 2", 0x2000C000, 16 * KIB),
]

LD_REGIONS = {
    "ram_ahb1_m0_stack": "USB-core stack",
    "ram_ahb1_spare": "board settings, shared",
    "ram_ahb1_m4_share": "main-to-USB shared page (stats)",
    "ram_ahb1_adchs": "ADC area (DMA descriptors with patch 0005)",
    "ram_ahb1_m0_share": "USB-to-main shared page",
}


def read_elf(path):
    """Return (sections, symbols) of a 32-bit little-endian ELF file."""
    with open(path, "rb") as f:
        b = f.read()
    if b[:4] != b"\x7fELF" or b[4] != 1 or b[5] != 1:
        raise ValueError("%s is not a 32-bit little-endian ELF file" % path)
    shoff, = struct.unpack_from("<I", b, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", b, 0x2E)
    raw = [struct.unpack_from("<10I", b, shoff + i * shentsize) for i in range(shnum)]

    def cstr(table, off):
        start = raw[table][4] + off
        return b[start:b.index(b"\0", start)].decode("ascii", "replace")

    sections = []
    for name, typ, flags, addr, _off, size, link, _info, _align, _ent in raw:
        sections.append({"name": cstr(shstrndx, name), "type": typ, "flags": flags,
                         "addr": addr, "size": size, "link": link})

    symbols = {}
    for s, (_n, typ, _f, _a, off, size, link, _i, _al, ent) in zip(sections, raw):
        if typ != 2:  # SHT_SYMTAB
            continue
        for k in range(size // 16):
            st_name, value, st_size, _info, _other, _shndx = struct.unpack_from(
                "<IIIBBH", b, off + k * 16)
            if st_name:
                symbols[cstr(link, st_name)] = value
    return sections, symbols


def alloc_ranges(sections):
    """Address ranges of the sections that take memory at run time."""
    out = []
    for s in sections:
        if s["flags"] & 0x2 and s["size"]:  # SHF_ALLOC
            out.append((s["addr"], s["addr"] + s["size"], s["name"]))
    return out


def define(path, name):
    """Value of '#define NAME value' in a C header, or None."""
    try:
        text = open(path, encoding="latin-1").read()
    except OSError:
        return None
    m = re.search(r"#define\s+%s\s+\(?\s*(0x[0-9A-Fa-f]+|\d+)\s*[uUlL]*\s*\)?" % name, text)
    return int(m.group(1), 0) if m else None


def ld_regions(path):
    """MEMORY regions of a linker script: name -> (origin, length)."""
    text = open(path, encoding="latin-1").read()
    out = {}
    for m in re.finditer(r"^\s*(\w+)\s*\([rwx]+\)\s*:\s*ORIGIN\s*=\s*(0x[0-9A-Fa-f]+)\s*,"
                         r"\s*LENGTH\s*=\s*(\d+)\s*([KM]?)", text, re.M):
        size = int(m.group(3)) * {"": 1, "K": KIB, "M": KIB * KIB}[m.group(4)]
        out[m.group(1)] = (int(m.group(2), 16), size)
    return out


def fmt(n):
    return "%d B" % n if n < KIB else "%.1f KiB" % (n / KIB)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    fw = sys.argv[1]
    m4_elf = os.path.join(fw, "airspy_rom_to_ram", "airspy_rom_to_ram.elf")
    m0_elf = os.path.join(fw, "airspy_m0", "airspy_m0.elf")
    stats_h = os.path.join(fw, "common", "airspy_stats.h")
    adchs_h = os.path.join(fw, "airspy_m4", "adchs.h")
    m4_ld = os.path.join(fw, "common", "LPC4370_M4_rom_to_ram.ld")
    m4_c = os.path.join(fw, "airspy_m4", "airspy_m4.c")

    m4_sections, m4_syms = read_elf(m4_elf)
    m0_sections, _ = read_elf(m0_elf)
    items = []  # (start, end, label)

    # Main-core code: linked at the shadow address 0 and copied into local
    # SRAM 1 at boot, so its RAM range comes from the linker symbols.
    text0, text1 = m4_syms["_text_ram"], m4_syms["_etext_ram"]
    note = []
    for blob, label in (("m0_bin", "USB-core image"), ("m0s_bin", "M0SUB image")):
        if blob in m4_syms and blob + "_size" in m4_syms:
            note.append("%s %s" % (fmt(m4_syms[blob + "_size"] - m4_syms[blob]), label))
    items.append((text0, text1, "main-core code and constants"
                  + (" (includes %s, only needed at boot)" % ", ".join(note) if note else "")))

    # Everything else the main core's image places in RAM (data, bss, ...)
    ram_lo, ram_hi = 0x10000000, 0x20010000
    for a, e, name in alloc_ranges(m4_sections):
        if ram_lo <= a < ram_hi:
            items.append((a, e, "main-core variables (%s)" % name))
    for a, e, name in alloc_ranges(m0_sections):
        if ram_lo <= a < ram_hi:
            items.append((a, e, "USB-core %s" % {".text": "code", ".data": "initialised data",
                                                  ".bss": "variables"}.get(name, name)))

    # Fixed buffers from the sources
    ring = define(stats_h, "AIRSPY_RING_BASE"), define(stats_h, "AIRSPY_RING_SIZE")
    ring2, half = define(stats_h, "AIRSPY_RING2_BASE"), define(stats_h, "AIRSPY_RING_HALF")
    stage = define(stats_h, "AIRSPY_STAGE_BASE"), define(stats_h, "AIRSPY_STAGE_SIZE")
    if ring[0] is not None and None not in (ring2, half):   # patch 0006: two halves
        items.append((ring[0], ring[0] + half, "send ring half A, even slots (USB reads it)"))
        items.append((ring2, ring2 + half, "send ring half B, odd slots (USB reads it)"))
        ring = (ring[0], 2 * half)
    elif None not in ring:
        items.append((ring[0], ring[0] + ring[1], "send ring (USB reads it)"))
    if None not in stage:
        items.append((stage[0], stage[0] + stage[1], "staging buffer"))
    dma = define(adchs_h, "USB_BULK_BUFFER_START"), define(adchs_h, "ADCHS_DATA_BUFFER_SIZE_BYTE")
    if None not in dma:
        items.append((dma[0], dma[0] + dma[1],
                      "ADC DMA ring" if None not in ring else "ADC DMA ring (USB also reads it)"))
    for name, (origin, length) in ld_regions(m4_ld).items():
        if name in LD_REGIONS:
            items.append((origin, origin + length, LD_REGIONS[name] + ", reserved"))
    # Main-core stack: grows down from the top of local SRAM 2. Patch 0005
    # keeps its top 4 KiB clear; stock has no fixed limit, so 4 KiB is shown.
    top = 0x10080000 + 72 * KIB
    items.append((top - 4 * KIB, top, "main-core stack" + ("" if None not in ring
                                                           else " (grows down; 4 KiB shown)")))

    m0s_halted = "#undef ENABLE_M0S" in open(m4_c, encoding="latin-1").read()

    print("RAM use by bank (LPC4370)\n")
    print("  %-14s %-11s %9s %9s %9s  %s" % ("Bank", "Address", "Size", "Used", "Free",
                                             "Largest free block"))
    details = []
    for bname, base, size in BANKS:
        end = base + size
        mine = sorted((max(a, base), min(e, end), lab) for a, e, lab in items
                      if a < end and e > base)
        used = 0
        gaps = []
        cur = base
        for a, e, _ in mine:
            if a > cur:
                gaps.append((cur, a))
            if e > cur:
                used += e - max(a, cur)
                cur = e
        if cur < end:
            gaps.append((cur, end))
        big = max(gaps, key=lambda g: g[1] - g[0]) if gaps else None
        print("  %-14s 0x%08X %9s %9s %9s  %s" % (
            bname, base, fmt(size), fmt(used), fmt(size - used),
            "%s at 0x%08X" % (fmt(big[1] - big[0]), big[0]) if big else "none"))
        lines = ["%s (0x%08X, %s):" % (bname, base, fmt(size))]
        for a, e, lab in sorted(mine + [(a, e, "FREE") for a, e in gaps]):
            lines.append("  0x%08X-0x%08X %10s  %s" % (a, e - 1, fmt(e - a), lab))
        if bname == "M0SUB SRAM":
            lines.append("  (the M0SUB core is %s; this bank sits behind a bridge, not on the"
                         " main bus matrix)" % ("halted at boot" if m0s_halted else "running"))
        details.append("\n".join(lines))

    print("\nDetails:\n")
    print("\n\n".join(details))


if __name__ == "__main__":
    main()
