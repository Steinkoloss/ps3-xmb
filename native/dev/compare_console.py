#!/usr/bin/env python3
"""Development: replay a captured console frame through the native renderer and diff every pass.

  compare_console.py FRAME_DIR [--preview build/qt/moyou-preview] [--images DIR]

FRAME_DIR is an export of a RenderDoc capture of the XMB running in RPCS3 (frame.json, the
render targets and the raw wave and particle streams). Exits 1 when the finished picture is off by more
than 0.15 of an 8-bit step on average, or 3 steps at the 99.9th percentile. The wave and the particles come from the
capture; every constant, texture and blend is the native renderer's own, for the date and time
read back from the capture. Firmware-derived data: keep the output local.
"""
import argparse, json, os, re, struct, subprocess, sys, tempfile
from pathlib import Path
import numpy as np

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "build/work"
SCREEN = ("ribbon", "composition", "display", "particles_quads", "particles_second")

def console(frame, name):
    path = next(p for p in frame.iterdir() if re.fullmatch(re.escape(name) + r"-\d+x\d+\.\w+", p.name))
    width, height = map(int, re.search(r"-(\d+)x(\d+)\.", path.name).groups())
    raw = path.read_bytes()
    if path.suffix == ".f16": return np.frombuffer(raw, np.float16).reshape(height, width, 4).astype(np.float32)
    return np.frombuffer(raw, np.uint8).reshape(height, width, 4)[..., [2, 1, 0, 3]].astype(np.float32) / 255

def ours(directory, name, height):
    path = next(p for p in directory.iterdir() if re.fullmatch(re.escape(name) + r"-\d+x\d+\.f32", p.name)); width, rows = map(int, re.search(r"-(\d+)x(\d+)\.f32", path.name).groups())
    return np.fromfile(path, np.float32).reshape(rows, width, 4)

def streams(frame, output):
    a0 = np.fromfile(frame / "ribbon.a0", ">f4").reshape(-1, 8); a8 = np.fromfile(frame / "ribbon.a8", ">f4").reshape(-1, 2)
    np.concatenate([a0[:, :7], a8], 1).astype("<f4").tofile(output / "mesh.f32")
    raw = np.fromfile(frame / "particles_quads.a0", np.uint8).reshape(-1, 32)
    position = raw[:, :16].copy().view(">f4"); rotation = raw[:, 16:24].copy().view(">f2")
    np.concatenate([position, rotation], 1).astype("<f4").tofile(output / "particles.bin")
    np.fromfile(frame / "composition.tex13-32x32.bgra", np.uint8).reshape(-1, 4)[:, ::-1].tofile(output / "noise.bin")

def constants(info, dumped, name, program):
    """(console, native) values of the constants a pass's programs read."""
    vertex = (WORK / "native-shaders-hdr" / program["vertex"]["glsl"]).read_text()
    registers = sorted({int(x) for x in re.findall(r"vc\[(\d+)\]", vertex) if int(x) < 512})
    vc = np.fromfile(dumped / (name + ".vc"), np.float32).reshape(-1, 4); fc = np.fromfile(dumped / (name + ".fc"), np.float32).reshape(-1, 4)
    fragment = program["fragment"]
    slots = sorted({int(k) for k in fragment["constants"]} | {o // 16 for p in fragment["parameters"] for o in p["constant_offsets"]})
    names = {}
    for p in program["vertex"]["parameters"]:
        if p["resource_index"] >= 0: names.setdefault("v%d" % p["resource_index"], p["name"])
    for p in fragment["parameters"]:
        for o in p["constant_offsets"]: names["f%d" % (o // 16)] = p["name"]
    registers = [r for r in registers if names.get("v%d" % r) not in ("_Colour1", "_Colour2") or name == "composition"]   # not uploaded
    for i, r in enumerate(registers): yield names.get("v%d" % r, "c[%d]" % r), info["vc"][i], vc[r]
    for i, s in enumerate(slots):
        if "fc" in info and i < len(info["fc"]): yield names.get("f%d" % s, "literal %d" % s), info["fc"][i], fc[s]

PROGRAMS = {"background": ("moyou/background.vpo", "moyou/back_colours0.fpo"), "ribbon": ("moyou/lines1.vpo", "moyou/lines1.fpo"),
    "composition": ("moyou/LinesController.vpo", "moyou/LinesController.fpo"), "glare-source-pre": ("moyou/background.vpo", "glutils/GlareSourcePre.fpo"),
    "display": ("moyou/background.vpo", "glutils/ToneApplyDisplay.fpo"), "particles_quads": ("particles/particles_quads.vpo", "particles/particles_quads.fpo"),
    "particles_second": ("particles/particles_second.vpo", "particles/particles_second.fpo")}
for l in range(6):
    PROGRAMS["glare-x-%d" % l] = PROGRAMS["glare-y-%d" % l] = ("glutils/Gaussian.vpo", "glutils/Gaussian.fpo")
    PROGRAMS["glare-sum-%d" % l] = ("moyou/background.vpo", "glutils/ApplyDisplay.fpo")

def main():
    p = argparse.ArgumentParser(); p.add_argument("frame", type=Path); p.add_argument("--preview", type=Path, default=ROOT / "build/qt/moyou-preview")
    p.add_argument("--images", type=Path, help="write console | native | 16x difference images here"); p.add_argument("--month", type=int, help="1-12, if the directory name does not start with it (dec21-...)")
    a = p.parse_args()
    info = json.loads((a.frame / "frame.json").read_text()); manifest = json.loads((WORK / "native-shaders-hdr/manifest.json").read_text())["programs"]
    slots = lambda f: sorted({int(k) for k in manifest[f]["constants"]} | {o // 16 for q in manifest[f]["parameters"] for o in q["constant_offsets"]})
    back = "lines/lib/moyou/back_colours0.fpo"; order = slots(back)
    value = lambda n: info["background"]["fc"][order.index(next(q for q in manifest[back]["parameters"] if q["name"] == n)["constant_offsets"][0] // 16)][0]
    day = value("_NightTime") / 2400; day += -0.5 if day >= 0.5 else 0.5
    month = (a.month or int(re.search(r"([a-z]{3})\d", a.frame.name) and {"jan":1,"feb":2,"mar":3,"apr":4,"may":5,"jun":6,"jul":7,"aug":8,"sep":9,"oct":10,"nov":11,"dec":12}[a.frame.name[:3]])) + value("_MonthTime") / 30
    with tempfile.TemporaryDirectory() as t:
        t = Path(t); streams(a.frame, t); dump = t / "dump"; dump.mkdir()
        r = subprocess.run([a.preview, "--shaders", WORK / "native-shaders-hdr", "--reference", WORK / "reference", "--cpu", WORK / "cpu-particles",
            "--spline", WORK / "native-verified/spline/original-ls.bin", "--preset", "clock", "--month", "%.9f" % month, "--hour", "%.9f" % (day * 24), "--frames", "3",
            "--replay", t, "--output", t / "out.png"], env=dict(os.environ, MOYOU_DUMP_PASSES=str(dump), QT_QPA_PLATFORM="offscreen"), capture_output=True, text=True)
        if r.returncode: sys.exit(r.stderr[-2000:])
        print("%s: month %.4f, %02d:%02d" % (a.frame.name, month, int(day * 24), int(day * 1440) % 60))
        print("%-18s %10s %10s %10s   %s" % ("pass", "mean |d|", "p99.9", "max", "(8-bit steps for screen passes, relative to the pass's peak otherwise)")); failed = False
        for name in info:
            c = console(a.frame, name); o = ours(dump, name, c.shape[0])
            if name not in ("background", "ribbon"): o = o[::-1]   # these two are stored bottom-up
            if c.shape != o.shape: print("%-18s size %s, native %s" % (name, c.shape[1::-1], o.shape[1::-1])); continue
            n = 2 if name == "ribbon" else 3; scale = 255 if name in SCREEN else 1 / max(1e-6, float(np.abs(c[..., :n]).max()))
            d = np.abs(c - o)[..., :n] * scale
            print("%-18s %10.4f %10.3f %10.3f" % (name, d.mean(), np.percentile(d, 99.9), d.max()))
            if name == "particles_second": failed = d.mean() > 0.15 or np.percentile(d, 99.9) > 3
            if a.images and name in SCREEN:
                from PIL import Image
                a.images.mkdir(parents=True, exist_ok=True); u8 = lambda x: (np.clip(x[..., :3], 0, 1) * 255 + 0.5).astype(np.uint8)
                Image.fromarray(np.concatenate([u8(c), u8(o), np.clip(np.abs(c - o)[..., :3] * 255 * 16, 0, 255).astype(np.uint8)], 1)).save(a.images / (name + ".png"))
        print("\nconstants that differ (console | native)")
        for name, (v, f) in PROGRAMS.items():
            program = {"vertex": manifest["lines/lib/" + v], "fragment": manifest["lines/lib/" + f]}
            for label, c, n in constants(info[name], dump, name, program):
                c, n = np.array(c), np.array(n, float)
                if "[2]" in label: continue   # depth row; nothing here tests depth
                if np.abs(c - n).max() > 2e-5 * max(1, np.abs(c).max()): print("  %-18s %-24s %s | %s" % (name, label, np.round(c, 6).tolist(), np.round(n, 6).tolist()))
    sys.exit(1 if failed else 0)

main()
