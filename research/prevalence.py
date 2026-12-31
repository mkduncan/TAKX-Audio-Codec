"""How often do real lossless files leave sample values unused? 15 s from the middle of lossless files at the Internet Archive.
Only statistics are printed; nothing is kept. Usage: prevalence.py <takc> <samples for each group>"""
import json, lzma, random, subprocess, sys, time, urllib.parse, urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import numpy as np
sys.path.insert(0, "tools")
from bench_public import canonical_wav_bytes, extract_wav_pcm
takc, N = sys.argv[1], int(sys.argv[2])
work = Path("work2").resolve(); work.mkdir(exist_ok=True)
H = {"User-Agent": "lossless-audio-statistics/1.0"}
def get(u, t=60):
    for k in range(3):
        try: return json.load(urllib.request.urlopen(urllib.request.Request(u, headers=H), timeout=t))
        except Exception as e: err = e; time.sleep(3)
    raise err
G = {"netlabel": 'collection:netlabels AND mediatype:audio AND format:"Flac"', "netlabel wav": 'collection:netlabels AND mediatype:audio AND format:"WAVE"',
     "opensource": 'collection:opensource_audio AND mediatype:audio AND format:"Flac"', "24 bit": 'mediatype:audio AND format:"24bit Flac" AND NOT collection:etree AND NOT collection:georgeblood', "concerts": 'collection:etree AND format:"Flac"'}
rnd = random.Random(20261231)
def ids(q):
    u = "https://archive.org/advancedsearch.php?" + urllib.parse.urlencode({"q": q, "fl[]": "identifier", "rows": 3000, "page": 1, "output": "json", "sort[]": "identifier asc"})
    r = get(u, 120)["response"]; d = [x["identifier"] for x in r["docs"]]; print(f"  {q}: {r['numFound']} items", flush=True)
    return rnd.sample(d, min(len(d), N * 2))
def probe(a):
    grp, i = a
    try:
        m = get(f"https://archive.org/metadata/{i}")
        f = [x for x in m.get("files", []) if x.get("format") in ("Flac", "24bit Flac", "WAVE", "AIFF") and x.get("source") == "original"]
        if not f: return None
        f = rnd.choice(f); u = f"https://archive.org/download/{i}/" + urllib.parse.quote(f["name"])
        p = json.loads(subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-of", "json", u], capture_output=True, timeout=90).stdout)["streams"]
        s = next(x for x in p if x["codec_type"] == "audio"); dur = float(s.get("duration", 60)); b = int(s.get("bits_per_raw_sample") or s.get("bits_per_sample") or 16)
        if b not in (16, 24) or int(s["channels"]) > 2: return None
        w = work / (i[:60] + grp.replace(" ", "") + ".wav")
        subprocess.run(["ffmpeg", "-nostdin", "-y", "-v", "error", "-ss", str(max(0, dur / 2 - 7)), "-t", "15", "-i", u, "-c:a", f"pcm_s{b}le", str(w)], check=True, timeout=180)
        sr, ch, bps, sf, pcm = extract_wav_pcm(w); w.unlink()
        raw = np.frombuffer(pcm, np.uint8).reshape(-1, b // 8)
        x = (np.frombuffer(pcm, "<i2").astype(np.int64) if b == 16 else raw[:, 0].astype(np.int64) | raw[:, 1].astype(np.int64) << 8 | raw[:, 2].astype(np.int8).astype(np.int64) << 16).reshape(-1, ch)
        if len(x) < 100000 or np.abs(x).max() < 50: return None
        q = int(max(4, np.quantile(np.abs(x), .5))); un = np.unique(x); inner = int((np.abs(un) <= q).sum()); fill = inner / (2 * q + 1); per = (np.abs(x) <= q).sum() / (2 * q + 1)
        def size(y):
            o = w.with_suffix(".takx"); w.write_bytes(canonical_wav_bytes((y.astype("<i2").tobytes() if b == 16 else y.astype("<i4").view(np.uint8).reshape(-1, 4)[:, :3].tobytes()), sr, ch, b, sample_format="pcm"))
            subprocess.run([takc, "-e", "-x", "-p2", "-tn1", "-overwrite", "-q", str(w), str(o)], check=True); n = o.stat().st_size; o.unlink(); w.unlink(); return n
        a0 = size(x); gain = None; low = int(np.bitwise_or.reduce(x.ravel())); low = (low & -low).bit_length() - 1
        if (fill < 0.97 and per > 3) or (b == 24 and fill < 0.6 and per > 0.5):
            y = np.searchsorted(un, x) - np.searchsorted(un, 0); bits = np.zeros(int(un[-1] - un[0]) + 1, np.uint8); bits[un - un[0]] = 1
            gain = (size(y), len(lzma.compress(np.packbits(bits).tobytes(), preset=6)))
        return dict(grp=grp, id=i, b=b, sr=sr, ch=ch, fill=fill, per=per, low=low, mono=ch == 2 and bool((x[:, 0] == x[:, 1]).all()), size=a0, pcm=len(pcm), gain=gain, small=un[un > 0][:8].tolist())
    except Exception as e:
        return f"{i}: {type(e).__name__} {str(e)[:100]}"
allr = []
for grp, q in G.items():
    try: L = ids(q)
    except Exception as e: print(grp, "query failed", e); continue
    got = []; bad = 0
    with ThreadPoolExecutor(6) as ex:
        for r in ex.map(probe, [(grp, i) for i in L]):
            if isinstance(r, dict) and len(got) < N: got.append(r)
            elif isinstance(r, str): bad += 1
    allr += got
    print(f"== {grp}: {len(got)} files ({bad} not read)")
    hit = [r for r in got if r["gain"]]
    for r in hit:
        n, side = r["gain"]; print(f"   {r['id'][:44]:44s} {r['b']} bit {r['sr']} filled {100*r['fill']:5.1f}% ({r['per']:.1f} a value) low bits {r['low']} mono {r['mono']} p2 {100*r['size']/r['pcm']:.2f}% -> {100*(n/r['size']-1):+.2f}% ({100*((n+side)/r['size']-1):+.2f}% with this 15 s' own table) {r['small']}")
    if got:
        sv = [1 - r["gain"][0] / r["size"] if r["gain"] else 0 for r in got]
        print(f"   {grp}: {len(hit)} of {len(got)} leave values unused; {sum(s > .01 for s in sv)} would be more than 1% smaller; mean over all {100*np.mean(sv):.2f}%; two equal channels {sum(r['mono'] for r in got)}; unused low bits {sum(r['low'] > 0 for r in got)}", flush=True)
sv = [1 - r["gain"][0] / r["size"] if r["gain"] else 0 for r in allr]
print(f"ALL {len(allr)} files: more than 1% smaller {sum(s > .01 for s in sv)}, more than 5% {sum(s > .05 for s in sv)}, mean {100*np.mean(sv):.2f}%")
