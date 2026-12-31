"""Upper limit of what a passage heard before can save (lags from 2050 samples to the whole piece): bits, blocks of 4096, every third block."""
import numpy as np
B = 4096
def white(x, P=32):
    n = len(x); L = 1 << (2 * n - 1).bit_length(); f = np.fft.rfft(x * np.hanning(n), L); r = np.fft.irfft(np.abs(f) ** 2)[:P + 1]; r[0] *= 1 + 1e-9
    a = np.zeros(P + 1); a[0] = 1; E = r[0]
    if E <= 0: return x
    for m in range(1, P + 1):
        k = -np.dot(a[:m], r[m:0:-1]) / E; a[:m + 1] = a[:m + 1] + k * a[:m + 1][::-1]; E *= 1 - k * k
        if E <= 0: break
    return np.convolve(x, a)[:n]
def gain(pcm, b, ch):
    raw = np.frombuffer(pcm, np.uint8).reshape(-1, b // 8)
    x = np.frombuffer(pcm, "<i2").astype(np.int64) if b == 16 else raw[:, 0].astype(np.int64) | raw[:, 1].astype(np.int64) << 8 | raw[:, 2].astype(np.int8).astype(np.int64) << 16
    x = x.reshape(-1, ch).astype(np.float64); N = len(x); bits = 0.0; L = 1 << (N + B).bit_length()
    for c in ([x[:, 0] + x[:, 1], x[:, 0] - x[:, 1]] if ch == 2 else [x[:, 0]]):
        if not np.any(c): continue
        e = white(c); cs = np.concatenate([[0], np.cumsum(e * e)]); F = np.fft.rfft(e, L)
        for s in range(B, N - B + 1, 3 * B):
            y = e[s:s + B]; E0 = np.dot(y, y)
            if E0 < B * 0.1: continue
            cor = np.fft.irfft(F * np.conj(np.fft.rfft(y, L)), L)[:N]; b1 = s - 2050 + 1
            if b1 < 1: continue
            p = np.arange(b1); en = cs[p + B] - cs[p]; sc = cor[:b1] ** 2 / (en + 1.0) * (cor[:b1] > 0); D = s - int(np.argmax(sc))
            idx = np.arange(s, s + B)[:, None] - D + np.array([-1, 0, 1]); Z = np.where(idx >= 0, e[np.clip(idx, 0, N - 1)], 0.0)
            w, *_ = np.linalg.lstsq(Z, y, rcond=None); r = y - Z @ w; g = 0.5 * np.log2((E0 + B * 0.1) / (np.dot(r, r) + B * 0.1)) * B - 40
            if g > 0: bits += 3 * g
    return bits
