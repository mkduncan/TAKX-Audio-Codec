"""Kinds of audio that the public corpora do not hold, made from their CC0 / public-domain tracks: size with each codec, decoded and compared."""
import json, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import numpy as np
sys.path.insert(0, str(Path(__file__).resolve().parent))
from codecs_list import build, one  # noqa: E402
from bench_public import load_manifest, prepare_excerpts, extract_wav_pcm, canonical_wav_bytes  # noqa: E402

tools = dict(x.split("=", 1) for x in sys.argv[2].split(",")); keys = sys.argv[3].split(",")
work = Path("work").resolve(); work.mkdir(exist_ok=True)
man, _ = load_manifest(Path("tools/public_corpus_v2.json"))
SRC = {t["id"][:2]: t for t in prepare_excerpts(man, Path("bench_corpus_cache"), work, tools.get("flac"))}
rng = np.random.default_rng(20261231)
out = []

def ints(i, secs=15, start=0):
    t = SRC[i]; b = t["bits_per_sample"]; ch = t["channels"]
    raw = np.frombuffer(t["pcm"], dtype=np.uint8).reshape(-1, b // 8)
    if b == 8: x = raw[:, 0].astype(np.int64) - 128
    elif b == 16: x = np.frombuffer(t["pcm"], "<i2").astype(np.int64)
    elif b == 24: x = (raw[:, 0].astype(np.int64) | raw[:, 1].astype(np.int64) << 8 | raw[:, 2].astype(np.int8).astype(np.int64) << 16)
    x = x.reshape(-1, ch)
    sr = t["sample_rate"]
    return x[int(start * sr):int((start + secs) * sr)], sr, b

def add(name, x, sr, bits, fmt="pcm"):
    ch = x.shape[1]
    if fmt == "float32": pcm = x.astype("<f4").tobytes(); bits = 32
    elif bits == 16: pcm = np.clip(x, -32768, 32767).astype("<i2").tobytes()
    elif bits == 24:
        y = np.clip(x, -(1 << 23), (1 << 23) - 1).astype("<i4"); pcm = y.view(np.uint8).reshape(-1, 4)[:, :3].tobytes()
    elif bits == 32: pcm = np.clip(x, -(1 << 31), (1 << 31) - 1).astype("<i4").tobytes()
    elif bits == 8: pcm = (np.clip(x, -128, 127) + 128).astype(np.uint8).tobytes()
    p = work / f"{name}.wav"; p.write_bytes(canonical_wav_bytes(pcm, sr, ch, bits, sample_format=fmt))
    out.append({"id": name, "wav_path": p, "pcm": pcm, "sample_rate": sr, "channels": ch, "bits_per_sample": bits, "sample_format": fmt})

def ff(name, i, args, dec=None, ext="wav", codec="pcm_s16le"):
    """encode with FFmpeg to `ext`, decode to PCM"""
    src = SRC[i]["wav_path"]; mid = work / f"{name}.mid.{ext}"; wav = work / f"{name}.ff.wav"
    if ext != "wav":
        subprocess.run(["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(src), "-t", "15", *args, str(mid)], check=True)
        subprocess.run(["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(mid), "-c:a", codec, str(wav)], check=True)
    else:
        subprocess.run(["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(src), "-t", "15", *args, "-c:a", codec, str(wav)], check=True)
    sr, ch, bps, sf, pcm = extract_wav_pcm(wav)
    p = work / f"{name}.wav"; p.write_bytes(canonical_wav_bytes(pcm, sr, ch, bps, sample_format=sf))
    out.append({"id": name, "wav_path": p, "pcm": pcm, "sample_rate": sr, "channels": ch, "bits_per_sample": bps, "sample_format": sf})

rock, rs, _ = ints("07"); elec, es, _ = ints("09"); piano, ps, _ = ints("03"); jazz24, js, _ = ints("12"); rock24, r24s, _ = ints("08"); gold, gs, _ = ints("06", 10)
# references: the same excerpts unchanged
add("ref_rock_16_44", rock, rs, 16); add("ref_elec_16_44", elec, es, 16); add("ref_piano_16_44", piano, ps, 16); add("ref_jazz_24_48", jazz24, js, 24); add("ref_gold_24_96", gold, gs, 24)
# bit depth and gain
add("pad24_of_16_rock", rock << 8, rs, 24); add("pad24_of_16_piano", piano << 8, ps, 24); add("pad24_of_20_jazz", (jazz24 >> 4) << 4, js, 24)
g = lambda x, f: np.rint(x * f).astype(np.int64)
pk = 32700 / np.abs(piano).max(); print("piano normalised by", pk)
add("norm16_piano_peak", g(piano, pk), ps, 16)
add("gain16_piano_+1.5dB", g(piano, 10 ** (1.5 / 20)), ps, 16)
q = np.abs(elec).max(); half = g(elec, 0.35)
add("gain16_elec_from_quiet_x2.2", g(half, 2.2), es, 16)
add("gain16_rock_from_quiet_x1.3", g(g(rock, 0.7), 1.3), rs, 16)
add("trunc16_gain_x1.3_floor", np.floor(g(rock, 0.7) * 1.3).astype(np.int64), rs, 16)
add("gain16_rock_+2.3dB_twice", g(g(rock, 0.7), 10 ** (2.3 / 20)), rs, 16); add("gain24_of_16_rock_-1.7dB_lsb_noise", g(rock * 256, 10 ** (-1.7 / 20)) + rng.integers(-1, 2, rock.shape), rs, 24)
add("gain24_of_16_rock_x0.83", g(rock * 256, 0.83), rs, 24); add("gain24_of_16_piano_x0.83", g(piano * 256, 0.83), ps, 24)
add("fade24_of_16_piano", np.rint(piano * 256 * np.linspace(1, 0, len(piano))[:, None]).astype(np.int64), ps, 24)
add("clipped16_rock_x3", g(rock, 3.0), rs, 16); add("dc_offset_piano_+1000", piano + 1000, ps, 16)
# sample rate conversion
ff("up_44to96_24_rock", "07", ["-ar", "96000"], codec="pcm_s24le"); ff("up_44to96_24_piano", "03", ["-ar", "96000"], codec="pcm_s24le")
ff("up_44to88_16_elec", "09", ["-ar", "88200"]); ff("up_48to192_24_jazz", "12", ["-ar", "192000", "-t", "8"], codec="pcm_s24le")
ff("lowpass16k_rock", "07", ["-af", "lowpass=f=15000:p=2,lowpass=f=15000:p=2,lowpass=f=15000:p=2,lowpass=f=15000:p=2"])
# decoded lossy files
for i, n in (("07", "rock"), ("09", "elec"), ("03", "piano")):
    ff(f"mp3_128_{n}", i, ["-c:a", "libmp3lame", "-b:a", "128k"], ext="mp3")
    ff(f"mp3_320_{n}", i, ["-c:a", "libmp3lame", "-b:a", "320k"], ext="mp3")
ff("aac_128_rock", "07", ["-c:a", "aac", "-b:a", "128k"], ext="m4a"); ff("opus_96_elec", "09", ["-c:a", "libopus", "-b:a", "96k"], ext="opus"); ff("vorbis_q5_rock", "07", ["-c:a", "libvorbis", "-q:a", "5"], ext="ogg")
# channels
mono = rock[:, :1]
add("mono_as_stereo_rock", np.repeat(mono, 2, 1), rs, 16); add("inverted_stereo_rock", np.hstack([mono, -mono]), rs, 16)
tp = lambda n: np.floor(rng.random(n) + rng.random(n)).astype(np.int64) - 1 + (rng.random(n) < 0)
hi = jazz24[:, :1] / 256.0
dith = lambda x: np.floor(x + rng.random(x.shape) + rng.random(x.shape) - 0.5).astype(np.int64)
add("mono_two_dithers_16_48", np.hstack([dith(hi), dith(hi)]), js, 16)
add("panned_mono_rock_R=0.7L", np.hstack([mono, g(mono, 0.7)]), rs, 16)
add("panned_mono_24_jazz_R=0.7L", np.hstack([jazz24[:, :1], g(jazz24[:, :1], 0.7)]), js, 24)
add("delayed_mono_12_samples", np.hstack([mono, np.vstack([np.zeros((12, 1), np.int64), mono[:-12]])]), rs, 16)
add("one_channel_silent", np.hstack([mono, 0 * mono]), rs, 16)
six = np.zeros((min(len(rock), 441000), 6), np.int64); six[:, 0:2] = rock[:len(six)]; six[:, 2] = (rock[:len(six), 0] + rock[:len(six), 1]) >> 1
add("51_only_front_16_44", six, rs, 16)
s2 = six.copy(); s2[:, 4:6] = np.vstack([np.zeros((400, 2), np.int64), g(rock[:len(six) - 400], 0.5)]); add("51_matrix_upmix_16_44", s2, rs, 16)
# silence, fades, dither
z = np.zeros((rs * 10, 2), np.int64); add("silence_10s_then_music_5s", np.vstack([z, piano[:rs * 5]]), rs, 16); add("silence_only_15s", np.zeros((rs * 15, 2), np.int64), rs, 16)
add("dither_noise_only", dith(np.zeros((rs * 15, 2))), rs, 16)
add("fade_out_dithered_16", dith(jazz24 / 256.0 * np.linspace(1, 0, len(jazz24))[:, None] ** 3), js, 16)
# float
add("f32_of_16_rock", rock / 32768.0, rs, 32, "float32"); add("f32_of_24_jazz", jazz24 / 8388608.0, js, 32, "float32")
add("f32_of_16_x0.7_rock", (rock / 32768.0).astype(np.float32) * np.float32(0.7), rs, 32, "float32")
n = min(len(rock24), len(jazz24)); mix = (rock24[:n] / 8388608.0).astype(np.float32) * np.float32(0.61) + (jazz24[:n] / 8388608.0).astype(np.float32) * np.float32(0.37)
add("f32_mix", mix, js, 32, "float32"); add("f32_mix_over_1.0", mix * np.float32(3.1), js, 32, "float32")
add("s32_of_24_jazz", jazz24 << 8, js, 32); add("s32_real_mix", np.rint(mix.astype(np.float64) * 2 ** 31).astype(np.int64), js, 32)
# speech, telephone, 8 bit
sp, ss, _ = ints("14", 15)
ff("speech_8k_16", "14", ["-ar", "8000"]); ff("speech_16k_16", "14", ["-ar", "16000"])
subprocess.run(["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(SRC["14"]["wav_path"]), "-ar", "8000", "-c:a", "pcm_mulaw", str(work / "mu.wav")], check=True)
subprocess.run(["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(work / "mu.wav"), "-c:a", "pcm_s16le", str(work / "mu16.wav")], check=True)
sr, ch, b, sf, pcm = extract_wav_pcm(work / "mu16.wav"); add("telephone_mulaw_as_16", np.frombuffer(pcm, "<i2").astype(np.int64).reshape(-1, ch), sr, 16)
add("8bit_as_16_rock", (rock >> 8) << 8, rs, 16); add("8bit_rock", rock >> 8, rs, 8)
# synthetic and loop-based music
t = np.arange(44100 * 15); sq = lambda f, d: np.where((t * f / 44100) % 1 < d, 1, 0)
env = 15 - (t // 735) % 16; tri = np.abs(((t * 110 / 44100) % 1) * 2 - 1) * 15 // 1
chip = (sq(440 * 2 ** ((t // 11025 % 4) / 12), .5) * env * 500 + sq(660, .25) * 4000 + tri * 700).astype(np.int64) - 8000
add("chiptune_square_triangle", np.repeat(chip[:, None], 2, 1), 44100, 16)
bar = elec[:es * 2]; add("exact_loop_2s_x7", np.vstack([bar] * 7), es, 16)
lead = np.vstack([ints("12", 14)[0] >> 8])[:len(bar) * 7]; m = min(len(lead), len(bar) * 7)
add("loop_under_other_music", (np.vstack([bar] * 7)[:m] // 2) + lead[:m] // 2, es, 16)
# very short files
for s in (0.02, 0.1, 0.5, 2.0): add(f"short_{s}s_rock", rock[rs * 3:rs * 3 + int(rs * s)], rs, 16)

S = build(tools); keys = [k for k in keys if k in S]; t0 = time.time()
with ThreadPoolExecutor(4) as ex:
    fut = {(t["id"], k): ex.submit(one, S[k], t, work, k) for t in out for k in keys}
    R = {t["id"]: {k: fut[t["id"], k].result() for k in keys} for t in out}
print(f"[{time.time()-t0:.0f}s] size in % of PCM; the last column is the smallest of the others and by how much -p4m is larger than it")
print(f"{'kind':30s} {'KiB':>6s} " + " ".join(f"{k.replace('takx_','T').replace('halac_','H').replace('flac_','fl').replace('tak_','k')[:7]:>7s}" for k in keys))
for t in out:
    r = R[t["id"]]; v = {}
    row = []
    for k in keys:
        x = r[k]
        if isinstance(x, list): v[k] = x[0]; row.append(f"{100*x[0]/len(t['pcm']):7.2f}")
        else: row.append("      -" if x is None else "  FAIL ")
    oth = {k: s for k, s in v.items() if not k.startswith("takx")}
    b = min(oth, key=oth.get); p = v.get("takx_p4m", 0); p2 = v.get("takx_p2", 0)
    print(f"{t['id'][:30]:30s} {len(t['pcm'])/1024:6.0f} " + " ".join(row) + f"  {b} p4m {100*(p/oth[b]-1):+.1f}% p2/fl8 {100*(p2/v.get('flac_8', oth[b])-1):+.1f}%", flush=True)
for t in out:
    for k in keys:
        if isinstance(R[t["id"]][k], str): print("BAD", t["id"], k, R[t["id"]][k][:200])
json.dump({t["id"]: {"pcm": len(t["pcm"]), **R[t["id"]]} for t in out}, open(sys.argv[1], "w"))
