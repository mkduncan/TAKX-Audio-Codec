"""Command lines of the codecs that are compared, and one function that encodes, decodes and compares every byte."""
import os, subprocess, sys, time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from bench_public import extract_wav_pcm, wine_path  # noqa: E402

NT = os.name == "nt"
WE = {**os.environ, "WINEDEBUG": "-all"}


def P(p):
    return str(p) if NT else wine_path(Path(p))


def build(tools):
    """tools: name -> path. Returns key -> (enc, dec, ext, env, supports(t))."""
    S = {}
    anyfmt = lambda t: True
    ints = lambda t: t["sample_format"] == "pcm"
    st24 = lambda t: ints(t) and t["channels"] <= 2 and t["bits_per_sample"] in (8, 16, 24)
    if "takc" in tools:
        b = tools["takc"]
        for p in ("p0", "p1", "p2", "p3", "p4", "p4m"):
            S["takx_" + p] = (lambda i, o, p=p: [b, "-e", "-x", "-" + p, "-tn1", "-overwrite", str(i), str(o)],
                              lambda i, o: [b, "-d", "-tn1", "-overwrite", "-q", str(i), str(o)], ".takx", None, anyfmt)
    if "takc_new" in tools:
        n = tools["takc_new"]
        for p in ("p0", "p1", "p2", "p3", "p4", "p4m"):
            S["new_" + p] = (lambda i, o, p=p: [n, "-e", "-x", "-" + p, "-tn1", "-overwrite", str(i), str(o)],
                             lambda i, o: [n, "-d", "-tn1", "-overwrite", "-q", str(i), str(o)], ".takx", None, anyfmt)
    if "flac" in tools:
        f = tools["flac"]
        for l in ("0", "2", "5", "8"):
            S["flac_" + l] = (lambda i, o, l=l: [f, "-f", "-s", "-" + l, "--no-padding", "-j1", "-o", str(o), str(i)],
                              lambda i, o: [f, "-d", "-f", "-s", "-o", str(o), str(i)], ".flac", None, ints)
    if "wavpack" in tools:
        w, wu = tools["wavpack"], tools["wvunpack"]
        for l in ("-f", "-h", "-hhx4"):
            S["wv" + l] = (lambda i, o, l=l: [w, l, "--no-threads", "-q", "-y", str(i), "-o", str(o)],
                           lambda i, o: [wu, "-q", "-y", str(i), "-o", str(o)], ".wv", None, anyfmt)
    if "mac" in tools:
        m = tools["mac"]
        for l in ("1000", "2000", "3000", "4000", "5000"):
            S["mac_c" + l] = (lambda i, o, l=l: [m, str(i), str(o), "-c" + l, "-threads=1"],
                              lambda i, o: [m, str(i), str(o), "-d", "-threads=1"], ".ape", None, anyfmt)
    if "ofr" in tools:
        d = Path(tools["ofr"])
        x = ".exe" if NT else ""
        for l in ("0", "2", "5", "8", "10", "max"):
            S["ofr_" + l] = (lambda i, o, l=l: [str(d / ("ofr" + x)), "--encode", "--preset", l, "--overwrite", "--silent", str(i), "--output", str(o)],
                             lambda i, o: [str(d / ("ofr" + x)), "--decode", "--overwrite", "--silent", str(i), "--output", str(o)], ".ofr", None,
                             lambda t: ints(t) and t["channels"] <= 2)
            S["off_" + l] = (lambda i, o, l=l: [str(d / ("off" + x)), "--encode", "--preset", l, "--overwrite", "--silent", str(i), "--output", str(o)],
                             lambda i, o: [str(d / ("off" + x)), "--decode", "--overwrite", "--silent", str(i), "--output", str(o)], ".off", None,
                             lambda t: not ints(t) and t["channels"] <= 2)
    if "sac" in tools:
        s = tools["sac"]
        for l in ("normal", "high", "veryhigh"):
            S["sac_" + l] = (lambda i, o, l=l: [s, "--encode", "--" + l, str(i), str(o)],
                             lambda i, o: [s, "--decode", str(i), str(o)], ".sac", None, st24)
    if "tak" in tools:
        t = ([] if NT else ["wine"]) + [tools["tak"]]
        for p in ("p0", "p1", "p2", "p3", "p4m"):
            S["tak_" + p] = (lambda i, o, p=p: t + ["-e", "-" + p, "-tn1", "-overwrite", "-silent", P(i), P(o)],
                             lambda i, o: t + ["-d", "-tn1", "-overwrite", "-silent", P(i), P(o)], ".tak", WE,
                             lambda x: ints(x) and x["channels"] <= 6)
    if "halac" in tools:
        h = ([] if NT else ["wine"]) + [tools["halac"]]
        for l in "0123456789":
            S["halac_" + l] = (lambda i, o, l=l: h + ["encode", "-" + l, "-f", "-q", "-t", "1", "-o", P(o), P(i)],
                               lambda i, o: h + ["decode", "-f", "-q", "-t", "1", "-o", P(o), P(i)], ".halac", WE, anyfmt)
    return S


def run(cmd, env=None, timeout=3000):
    t0 = time.perf_counter()
    if NT:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, timeout=timeout)
        return p.returncode, time.perf_counter() - t0, 0.0, p.stdout[-300:]
    p = subprocess.Popen(["timeout", str(timeout)] + cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    out = p.stdout.read()
    _, st, ru = os.wait4(p.pid, 0)
    p.returncode = os.waitstatus_to_exitcode(st)
    return p.returncode, time.perf_counter() - t0, ru.ru_utime + ru.ru_stime, out[-300:]


def one(spec, t, work, key):
    """size, encode CPU s, decode CPU s, or an error text"""
    enc, dec, ext, env, ok = spec
    if not ok(t):
        return None
    e = Path(work) / f"{key}_{t['id']}{ext}"
    d = Path(work) / f"{key}_{t['id']}.dec.wav"
    try:
        rc, w1, c1, out = run(enc(t["wav_path"], e), env)
        if rc or not e.is_file():
            return f"encode failed ({rc}): {out!r}"
        rc, w2, c2, out = run(dec(e, d), env)
        if rc or not d.is_file():
            return f"decode failed ({rc}): {out!r}"
        got = extract_wav_pcm(d)
        if got[4] != t["pcm"]:
            return f"NOT LOSSLESS (format {got[:4]}, {len(got[4])} bytes of {len(t['pcm'])})"
        return [e.stat().st_size, round(c1 or w1, 3), round(c2 or w2, 3)]
    except Exception as ex:  # a codec that cannot take the file is a result too
        return f"{type(ex).__name__}: {ex}"
    finally:
        e.unlink(missing_ok=True)
        d.unlink(missing_ok=True)
