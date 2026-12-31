"""Do the gains on the corpus hold for other public files? 15 s from the middle of lossless files at the Internet Archive.
Only statistics are printed; nothing is kept. wild.py <released takc> <fast takc> <value map takc> <flac> <files for each group> <minutes>"""
import json, os, random, subprocess, sys, time, urllib.parse, urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import numpy as np
sys.path.insert(0, "tools"); sys.path.insert(0, "research")
from bench_public import extract_wav_pcm
rel, fast, flac = sys.argv[1:4]; N = int(sys.argv[4]); END = time.time() + 60 * float(sys.argv[5])
work = Path("work2").resolve(); work.mkdir(exist_ok=True)
H = {"User-Agent": "lossless-audio-statistics/1.0"}
V = []
for l in Path("research/variants.txt").read_text().splitlines():
    n, x, e, a = [y.strip() for y in l.split("|")]; V.append((n, {"rel": rel, "fast": fast, "flac": "flac"}[x], e, a))
def get(u, t=60):
    for k in range(3):
        try: return json.load(urllib.request.urlopen(urllib.request.Request(u, headers=H), timeout=t))
        except Exception as e: err = e; time.sleep(3)
    raise err
G = {"netlabel": 'collection:netlabels AND mediatype:audio AND format:"Flac"', "netlabel wav": 'collection:netlabels AND mediatype:audio AND format:"WAVE"',
     "opensource": 'collection:opensource_audio AND mediatype:audio AND format:"Flac"', "24 bit": 'mediatype:audio AND format:"24bit Flac" AND NOT collection:etree AND NOT collection:georgeblood', "concerts": 'collection:etree AND format:"Flac"'}
rnd = random.Random(20270102)
def ids(q):
    u = "https://archive.org/advancedsearch.php?" + urllib.parse.urlencode({"q": q, "fl[]": "identifier", "rows": 3000, "page": 1, "output": "json", "sort[]": "identifier desc"})
    d = [x["identifier"] for x in get(u, 120)["response"]["docs"]]
    return rnd.sample(d, min(len(d), N * 2))
def probe(a):
    grp, i = a
    if time.time() > END or cnt[grp] >= N: return None
    try:
        m = get(f"https://archive.org/metadata/{i}")
        f = [x for x in m.get("files", []) if x.get("format") in ("Flac", "24bit Flac", "WAVE", "AIFF") and x.get("source") == "original"]
        if not f: return None
        f = random.Random(i).choice(f); u = f"https://archive.org/download/{i}/" + urllib.parse.quote(f["name"])
        p = json.loads(subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-of", "json", u], capture_output=True, timeout=90).stdout)["streams"]
        s = next(x for x in p if x["codec_type"] == "audio"); dur = float(s.get("duration", 60)); b = int(s.get("bits_per_raw_sample") or s.get("bits_per_sample") or 16)
        if b not in (16, 24) or int(s["channels"]) > 2: return None
        w = work / (i[:60] + grp.replace(" ", "") + ".wav")
        subprocess.run(["ffmpeg", "-nostdin", "-y", "-v", "error", "-ss", str(max(0, dur / 2 - 7)), "-t", "15", "-i", u, "-map_metadata", "-1", "-fflags", "+bitexact", "-c:a", f"pcm_s{b}le", str(w)], check=True, timeout=180)
        sr, ch, bps, sf, pcm = extract_wav_pcm(w)
        if len(pcm) < 100000 * b // 8 or not any(pcm[len(pcm) // 2:len(pcm) // 2 + 20000]): w.unlink(); return None
        R = {}
        for name, exe, env, arg in V:
            o = w.with_suffix(".flac" if exe == "flac" else ".takx"); d = w.with_suffix(".d.wav"); e = {**os.environ, **dict(x.split("=") for x in env.split())}
            if exe == "flac": subprocess.run([flac, arg, "-s", "-f", "-o", str(o), str(w)], check=True)
            else:
                subprocess.run([exe, "-e", "-x", arg, "-tn1", "-overwrite", "-q", str(w), str(o)], check=True, env=e)
                subprocess.run([fast if "VTAB" in env else rel, "-d", "-tn1", "-overwrite", "-q", str(o), str(d)], check=True)
                assert extract_wav_pcm(d)[4] == pcm, f"NOT EQUAL {name}"
                d.unlink()
            R[name] = o.stat().st_size; o.unlink()
        w.unlink(); cnt[grp] += 1
        return dict(grp=grp, id=i, b=b, sr=sr, ch=ch, R=R, pcm=len(pcm))
    except AssertionError as e:
        print("ERROR", i, e, flush=True)
    except Exception as e:
        return f"{i}: {type(e).__name__} {str(e)[:80]}"
cnt = dict.fromkeys([*G, "known"], 0); jobs = []
for grp, q in G.items():
    try: jobs.append([(grp, i) for i in ids(q)])
    except Exception as e: print(grp, "query failed", e)
first = []
for x in Path("research/first.txt").read_text().split():
    try: first.append(("known", get("https://archive.org/advancedsearch.php?" + urllib.parse.urlencode({"q": f"identifier:{x}*", "fl[]": "identifier", "rows": 5, "page": 1, "output": "json"}))["response"]["docs"][0]["identifier"]))
    except Exception as e: print("not found", x, type(e).__name__)
J = first + [x for t in zip(*jobs) for x in t]; got = []; bad = 0
with ThreadPoolExecutor(5) as ex:
    for r in ex.map(probe, J):
        if isinstance(r, dict): got.append(r)
        elif isinstance(r, str): bad += 1
def table(name, L):
    if not L: return
    print(f"\n== {name}: {len(L)} files, {sum(r['pcm'] for r in L)/1e6:.0f} MB")
    pairs = {n: n.split("_")[0] for n, *_ in V if "_" in n and not n.startswith("flac")}
    for n, *_ in V:
        t = sum(r["R"][n] for r in L); s = f"{n:12s} {t:11d} {100*t/sum(r['pcm'] for r in L):7.3f}% of PCM, mean of files {100*np.mean([r['R'][n]/r['pcm'] for r in L]):7.3f}%"
        if n in pairs:
            q = pairs[n]; ch = np.sort([100 * (r["R"][n] / r["R"][q] - 1) for r in L])
            s += f" | against {q}: total {100*(t/sum(r['R'][q] for r in L)-1):+.3f}%, mean {ch.mean():+.3f}%, median {np.median(ch):+.3f}%, best {ch[0]:+.2f}% 5% of the files below {np.quantile(ch,.05):+.2f}%, worst {ch[-1]:+.2f}%, smaller by >1%: {int((ch < -1).sum())}, >10%: {int((ch < -10).sum())}, larger by >0.5%: {int((ch > .5).sum())}"
        print(s)
print(f"{len(got)} files, {bad} not read")
for r in got:
    z = r["R"]; print(f"  {r['grp'][:12]:12s} {r['id'][:36]:36s} {r['b']}/{r['sr']}/{r['ch']} p0 {100*z['p0']/r['pcm']:6.2f} " + " ".join(f"{n} {100*(z[n]/z[n.split('_')[0]]-1):+6.2f}" for n, *_ in V if "_" in n and not n.startswith("flac")))
for g in [*G, "known"]: table(g, [r for r in got if r["grp"] == g])
table("all without the known", [r for r in got if r["grp"] != "known"])
