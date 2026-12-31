"""How much could a passage that was heard before save? Residual of one fixed predictor for the whole track (so that the filter does not
depend on the time), blocks of 4096: best lag by correlation, three taps by least squares, 40 bits for each block that uses it.
The saving is 0.5 log2(E0/E1) for each sample, given in % of the released -p4m size. Usage: ltp.py <takc>"""
import subprocess, sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path
import numpy as np
sys.path.insert(0, "tools")
from bench_public import load_manifest, prepare_excerpts
takc = sys.argv[1]; work = Path("work").resolve(); work.mkdir(exist_ok=True); B = 4096
def load(t):
    b, ch = t["bits_per_sample"], t["channels"]; raw = np.frombuffer(t["pcm"], np.uint8).reshape(-1, b // 8)
    x = raw[:, 0].astype(np.int64) - 128 if b == 8 else np.frombuffer(t["pcm"], "<i2").astype(np.int64) if b == 16 else raw[:, 0].astype(np.int64) | raw[:, 1].astype(np.int64) << 8 | raw[:, 2].astype(np.int8).astype(np.int64) << 16
    return x.reshape(-1, ch).astype(np.float64)
def white(x, P=32):
    n = len(x); f = np.fft.rfft(x * np.hanning(n), 2 * n); r = np.fft.irfft(np.abs(f) ** 2)[:P + 1]; r[0] *= 1 + 1e-9
    a = np.zeros(P + 1); a[0] = 1; E = r[0]
    for m in range(1, P + 1):
        k = -np.dot(a[:m], r[m:0:-1]) / E; a[:m + 1] = a[:m + 1] + k * a[:m + 1][::-1]; E *= 1 - k * k
    return np.convolve(x, a)[:n]
def one(t):
    x = load(t); N = len(x); f = work / (t["id"] + ".ltp.takx")
    subprocess.run([takc, "-e", "-x", "-p4m", "-tn1", "-overwrite", "-q", str(t["wav_path"]), str(f)], check=True); size = f.stat().st_size
    lim = {"2k-32k": (2050, 32768), "32k-all": (32769, N)}; bits = dict.fromkeys(lim, 0.0); use = dict.fromkeys(lim, 0); tot = 0; any_bits = 0.0
    L = 1
    while L < N + B: L *= 2
    chans = [x[:, 0], x[:, 1]] if x.shape[1] == 2 else [x[:, c] for c in range(min(2, x.shape[1]))]
    if x.shape[1] == 2: chans = [chans[0] + chans[1], chans[0] - chans[1]]
    for c in chans:
        if not np.any(c): continue
        e = white(c); cs = np.concatenate([[0], np.cumsum(e * e)]); F = np.fft.rfft(e, L)
        for s in range(B, N - B + 1, B):
            y = e[s:s + B]; E0 = np.dot(y, y); tot += 1
            if E0 < 1: continue
            # corr[p] = sum_i e[p + i] y[i]
            cor = np.fft.irfft(F * np.conj(np.fft.rfft(y, L)), L)[:N]; best_any = 0.0
            for k, (lo, hi) in lim.items():
                a, b = max(0, s - hi), s - lo + 1
                if b <= a: continue
                p = np.arange(a, b); en = cs[np.minimum(p + B, N)] - cs[p]; sc = cor[a:b] ** 2 / (en + 1.0) * (cor[a:b] > 0)
                p0 = a + int(np.argmax(sc)); D = s - p0
                idx = np.arange(s, s + B)[:, None] - D + np.array([-1, 0, 1]); ok = (idx >= 0) & (idx < s + B); Z = np.where(ok, e[np.clip(idx, 0, N - 1)], 0.0)
                w, *_ = np.linalg.lstsq(Z, y, rcond=None); r = y - Z @ w; g = 0.5 * np.log2(E0 / max(np.dot(r, r), 1e-3 * B)) * B - 40
                if g > 0: bits[k] += g; use[k] += 1; best_any = max(best_any, g)
            any_bits += best_any
    return f"{t['id'][:34]:34s} -p4m {size:9d}  " + "  ".join(f"lag {k}: {-100*bits[k]/8/size:+.2f}% ({100*use[k]/max(tot,1):.0f}% of the blocks)" for k in lim) + f"  either {-100*any_bits/8/size:+.2f}%"
if __name__ == "__main__":
    man, _ = load_manifest(Path("tools/public_corpus_v2.json"))
    T = [t for t in prepare_excerpts(man, Path("bench_corpus_cache"), work, None) if t["sample_format"] == "pcm"]
    with ProcessPoolExecutor(4) as ex:
        for r in ex.map(one, T): print(r, flush=True)
