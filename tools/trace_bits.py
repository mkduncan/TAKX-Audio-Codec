#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Turn decoder TAK_TRACE output into a bit budget.

Usage: python trace_bits.py <trace file> [<trace file> ...]

The decoder (takdecomp) prints one line per frame, channel, subframe and
residue block when TAK_TRACE is set; this script sums those lines into the
categories an encoder can actually influence, so two streams of the same audio
can be compared bit for bit.
"""
import sys
from collections import Counter


def parse(path):
    out = {"FRAME": [], "CHN": [], "SF": [], "RES": [], "DEC": []}
    with open(path, encoding="utf-8", errors="replace") as fh:
        for line in fh:
            parts = line.split()
            if not parts or parts[0] not in out:
                continue
            kv = {}
            for p in parts[1:]:
                if "=" in p:
                    k, v = p.split("=", 1)
                    kv[k] = v
            out[parts[0]].append(kv)
    return out


def pct(part, whole):
    return 100.0 * part / whole if whole else 0.0


def report(path):
    d = parse(path)
    frames = d["FRAME"]
    if not frames:
        print(f"{path}: no trace lines")
        return

    bps = int(frames[0]["bps"])
    ch = int(frames[0]["ch"])
    uval = int(frames[0]["uval"])
    sscale = int(frames[0]["sscale"])
    samples = sum(int(f["n"]) for f in frames)
    coded_samples = samples * ch

    total = sum(int(c["bits"]) for c in d["CHN"])
    warm = sum(int(s["warm"]) for s in d["SF"])
    desc = sum(int(s["desc"]) for s in d["SF"])
    resid = sum(int(s["resid"]) for s in d["SF"])
    chan_hdr = total - (warm + desc + resid)

    print(f"=== {path}")
    print(f"frames={len(frames)} samples/chan={samples} coded_samples={coded_samples} "
          f"bps={bps} ch={ch} uval={uval} subframe_scale={sscale}")
    print(f"channel bits total {total}  = {total / 8:.0f} bytes  "
          f"({pct(total, coded_samples):.3f} bits/coded sample)")

    for name, bits in (("chan header", chan_hdr), ("warmup residues", warm),
                       ("filter descriptors", desc), ("filter residuals", resid)):
        print(f"  {name:20s} {bits:12d} bits  {pct(bits, total):6.2f}%  "
              f"{pct(bits, coded_samples):6.3f} bits/sample")

    # Per-channel decisions.
    lpc = Counter(int(c["lpc"]) for c in d["CHN"])
    shift = Counter(int(c["shift"]) for c in d["CHN"])
    nsub = Counter(int(c["nsub"]) for c in d["CHN"])
    print(f"  lpc_mode hist {dict(sorted(lpc.items()))}  sample_shift {dict(sorted(shift.items()))}")
    print(f"  subframe count hist {dict(sorted(nsub.items()))}")

    filt = [s for s in d["SF"] if s["filt"] == "1"]
    filt_len = sum(int(s["len"]) for s in filt)
    all_len = sum(int(s["len"]) for s in d["SF"])
    print(f"  filtered subframes {len(filt)}/{len(d['SF'])} covering "
          f"{pct(filt_len, all_len):.1f}% of samples")
    if filt:
        print(f"  filter order hist {dict(sorted(Counter(int(s['ord']) for s in filt).items()))}")
        print(f"  dshift hist       {dict(sorted(Counter(int(s['dshift']) for s in filt).items()))}")
        print(f"  size hist         {dict(sorted(Counter(int(s['size']) for s in filt).items()))}")
        print(f"  filter_quant hist {dict(sorted(Counter(int(s['fq']) for s in filt).items()))}")

    dmode = Counter(int(x["mode"]) for x in d["DEC"])
    print(f"  decorrelation mode hist {dict(sorted(dmode.items()))}")

    # Residue entropy modes, weighted by the bits they spend. Warmup blocks are
    # excluded: their bits are already counted under "warmup residues".
    mode_bits = Counter()
    mode_win = Counter()
    part_bits = 0
    for r in d["RES"]:
        if r.get("k") != "0":
            continue
        bits = int(r["bits"])
        part_bits += bits
        modes = r["modes"].split(",")
        if r["part"] == "0":
            mode_bits[modes[0]] += bits
            mode_win[modes[0]] += int(r["nwin"])
        else:
            # Split the block's bits evenly across its windows: exact per-window
            # costs are not visible after the fact.
            share = bits / len(modes)
            for m in modes:
                mode_bits[m] += share
                mode_win[m] += 1
    top = sorted(mode_bits.items(), key=lambda kv: -kv[1])[:10]
    print(f"  residue bits in blocks {part_bits}  top modes (mode: bits, windows): "
          + ", ".join(f"{m}: {b:.0f}/{mode_win[m]}" for m, b in top))


if __name__ == "__main__":
    for p in sys.argv[1:]:
        report(p)
        print()
