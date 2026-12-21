"""Automated Titan480 IFE test suite for the RMX3371 lab kernel (boot-pixfull-v4d or later).

Runs every recipe-level test on the phone over adb, checks each against an expected outcome
and writes RESULTS.md plus key images into OUT. Needs: phone booted on the lab kernel,
vendor.camera-provider-rmx stopped, raw480_test=Y, isp480-oneshot and the base recipes in
/data/local/tmp (nv12-wb-baseline.txt, full-nv12.txt, full-raw.txt, full-lsc-lens.txt,
lsc-lens/, dmitest/).
Usage: python isp_suite.py OUTDIR
"""
import os, struct, subprocess, sys, time, zlib

OUT = sys.argv[1]
os.makedirs(OUT, exist_ok=True)
T = "/data/local/tmp"
ENV = "LENS=/dev/v4l-subdev28 FOCUS=1100 SENSOR=/dev/v4l-subdev27 EXPOSURE=1500"
SLOT = 512 << 10
results = []


def sh(cmd, timeout=180):
    return subprocess.run(["adb", "shell", cmd], capture_output=True, text=True,
                          timeout=timeout).stdout


def push_text(name, text):
    p = os.path.join(OUT, "recipes", name)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w", newline="\n") as f:
        f.write(text)
    subprocess.run(["adb", "push", p, f"{T}/suite/{name}"], capture_output=True)
    return f"{T}/suite/{name}"


def base(name):
    return sh(f"cat {T}/{name}")


def run(name, recipe_text, stats=False, raw=False, png=True):
    """Push and run a recipe; return dict(text, stats bytes, png path)."""
    r = push_text(name + ".txt", recipe_text)
    extra = ""
    if stats:
        extra += f"STATSOUT={T}/suite/{name}.st "
    if raw:
        extra += f"RAWOUT={T}/suite/{name}.raw "
    out = sh(f"cd {T}; {ENV} {extra} ./isp480-oneshot --full {r} {T}/suite/{name}.png 2>&1")
    res = {"text": out, "png": None, "st": None, "raw": None}
    if png:
        lp = os.path.join(OUT, name + ".png")
        subprocess.run(["adb", "pull", f"{T}/suite/{name}.png", lp], capture_output=True)
        res["png"] = lp if os.path.exists(lp) else None
    if stats:
        lp = os.path.join(OUT, name + ".st")
        subprocess.run(["adb", "pull", f"{T}/suite/{name}.st", lp], capture_output=True)
        res["st"] = open(lp, "rb").read() if os.path.exists(lp) else None
        sh(f"rm -f {T}/suite/{name}.st")
    if raw:
        lp = os.path.join(OUT, name + ".raw")
        subprocess.run(["adb", "pull", f"{T}/suite/{name}.raw", lp], capture_output=True)
        res["raw"] = lp
        sh(f"rm -f {T}/suite/{name}.raw")
    return res


def field(text, key):
    for tok in text.replace("\n", " ").split():
        if tok.startswith(key + "="):
            v = tok.split("=", 1)[1]
            try:
                return int(v, 0) if not v.replace(".", "").isdigit() or "." not in v else float(v)
            except ValueError:
                return v
    return None


def ymean(text):
    for line in text.splitlines():
        if line.startswith("Y ") and "mean=" in line:
            return float(line.split("mean=")[1].split()[0])
    return None


def clean(text):
    return (field(text, "timeout") == 0 and field(text, "overflow") == 0 and
            field(text, "violation") == 0 and field(text, "size") == 0)


def png_rgb(path, step=8):
    """Tiny PNG reader (8-bit RGB or grey, non-interlaced) -> per-channel means + corner/centre map."""
    d = open(path, "rb").read()
    pos, idat, w = 8, b"", 0
    while pos < len(d):
        ln, typ = struct.unpack(">I4s", d[pos:pos + 8])
        body = d[pos + 8:pos + 8 + ln]
        if typ == b"IHDR":
            w, h, depth, ctype = struct.unpack(">IIBB", body[:10])
        elif typ == b"IDAT":
            idat += body
        pos += 12 + ln
    ch = 3 if ctype == 2 else 1
    raw = zlib.decompress(idat)
    stride = w * ch
    rows, prev = [], bytearray(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - ch] if i >= ch else 0
            b = prev[i]
            c = prev[i - ch] if i >= ch else 0
            if f == 1: line[i] = (line[i] + a) & 255
            elif f == 2: line[i] = (line[i] + b) & 255
            elif f == 3: line[i] = (line[i] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c; pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(bytes(line)); prev = line
    s = [0] * ch; n = 0
    for y in range(0, h, step):
        for x in range(0, w, step):
            for c in range(ch):
                s[c] += rows[y][x * ch + c]
            n += 1
    def box(x0, y0):
        t = 0; k = 0
        for y in range(int(y0 * h), int(y0 * h + h / 8), 4):
            for x in range(int(x0 * w), int(x0 * w + w / 8), 4):
                t += sum(rows[y][x * ch:x * ch + ch]); k += ch
        return t / k
    centre = box(7 / 16, 7 / 16)
    corners = [box(0, 0), box(7 / 8, 0), box(0, 7 / 8), box(7 / 8, 7 / 8)]
    return {"mean": [v / n for v in s], "centre": centre, "corner_ratio": min(corners) / max(centre, 1)}


def check(name, ok, detail):
    results.append((name, "PASS" if ok else "FAIL", detail))
    print(f"[{'PASS' if ok else 'FAIL'}] {name}: {detail}", flush=True)


sh(f"mkdir -p {T}/suite")
B_CROP = base("nv12-wb-baseline.txt")
B_FULL = base("full-nv12.txt")
B_LSC = base("full-lsc-lens.txt")
t0 = time.time()

# 1. Capture paths
r = run("raw-full", base("full-raw.txt"), png=False)
check("raw 4624x3468 PLAIN16", clean(r["text"]) and (ymean(r["text"]) or 0) > 1, f"mean={ymean(r['text'])}")
r = run("crop-nv12", B_CROP)
check("NV12 2048x1536 centre crop", clean(r["text"]) and (ymean(r["text"]) or 0) > 1, f"mean={ymean(r['text'])}")
base_crop = png_rgb(r["png"])
r = run("full-nv12", B_FULL)
check("NV12 2312x1734 full FOV (MNDS 2:1)", clean(r["text"]) and (ymean(r["text"]) or 0) > 1, f"mean={ymean(r['text'])}")
base_full = png_rgb(r["png"])

# 2. Repeatability (static scene expected; a moving fan adds noise)
ms = [ymean(run(f"repeat{i}", B_CROP, png=False)["text"]) for i in range(3)]
spread = (max(ms) - min(ms)) / max(max(ms), 1)
check("repeatability, 3 captures", spread < 0.05, f"means={ms} spread={spread:.1%}")

# 3. DMI ports
r = run("dmi", base("dmitest/dmitest.txt"), png=False)
lines = [l for l in r["text"].splitlines() if l.startswith("DMI ")]
bad = [l for l in lines if " 0 mismatched" not in l]
check("DMI read-back (gamma x3, GTM, linearization, pedestal x2)", len(lines) == 7 and not bad,
      "; ".join(lines) if bad else f"{len(lines)} tables exact")

# 4. Lens shading
r = run("full-lsc", B_LSC)
lsc = png_rgb(r["png"])
check("LSC40 lens table lifts corners", lsc["corner_ratio"] > base_full["corner_ratio"] * 1.3,
      f"min corner/centre {base_full['corner_ratio']:.2f} -> {lsc['corner_ratio']:.2f}")

# 5. Colour correction
CC_ID = ("reg 0x3a68 0x80\nreg 0x3a6c 0\nreg 0x3a70 0x800000\nreg 0x3a74 0\nreg 0x3a78 0\n"
         "reg 0x3a7c 0x80\nreg 0x3a80 0\nreg 0x3a84 0\nreg 0x3a88 0\nreg 0x3a60 1\n")
r = run("cc-identity", B_CROP + "\n" + CC_ID)
cid = png_rgb(r["png"])
d = max(abs(a - b) / max(b, 1) for a, b in zip(cid["mean"], base_crop["mean"]))
check("CC13 identity = no CC", d < 0.08, f"max channel diff {d:.1%}")
r = run("cc-swap", B_CROP + "\n" + CC_ID.replace("reg 0x3a68 0x80", "reg 0x3a68 0").replace("reg 0x3a78 0\n", "reg 0x3a78 0x80\n"))
sw = png_rgb(r["png"])
check("CC13 swap (out G = in R)", abs(sw["mean"][1] - sw["mean"][0]) / max(sw["mean"][0], 1) < 0.08,
      f"R={sw['mean'][0]:.1f} G={sw['mean'][1]:.1f} B={sw['mean'][2]:.1f}")

# 6. Gamma
G_ID = "\n".join(f"dmi 0x3e08 {s} {T}/dmitest/gid.txt" for s in (1, 2, 3)) + "\nreg 0x3e58 0\nreg 0x3e5c 0\nreg 0x3e60 1\n"
r = run("gamma-identity", B_CROP + "\n" + G_ID)
gi = png_rgb(r["png"])
d = max(abs(a - b) / max(b, 1) for a, b in zip(gi["mean"], base_crop["mean"]))
check("Gamma16 identity = no gamma", d < 0.08, f"max channel diff {d:.1%}")
r = run("gamma-stock", B_CROP + "\n" + G_ID.replace("gid.txt", "gst.txt"))
gs = png_rgb(r["png"])
check("Gamma16 stock curve brightens mid-tones", sum(gs["mean"]) > sum(base_crop["mean"]) * 1.3,
      f"mean {sum(base_crop['mean'])/3:.1f} -> {sum(gs['mean'])/3:.1f}")

# 7. Statistics: every block
def bg(b, wm, h=32, v=24, rw=144, rh=144, hi=0x20, pre=""):
    o = [pre, f"reg 0x{b+8:x} 0", f"reg 0x{b+0xc:x} 0x{(h-1)<<16:x}", f"reg 0x{b+0x10:x} {rw-1}",
         f"reg 0x{b+0x14:x} 0x{(v-1)<<16:x}", f"reg 0x{b+0x18:x} {rh-1}",
         f"reg 0x{b+hi:x} 0x3fff3fff", f"reg 0x{b+hi+4:x} 0x3fff3fff", f"reg 0x{b+hi+8:x} 0",
         f"reg 0x{b+hi+12:x} 0", f"reg 0x{b:x} 0xffff0001", f"reg 0x{wm:x} 0x10001", f"reg 0x{wm+0x18:x} 0xa"]
    return "\n".join(o) + "\n"

def zero_dmi(port, sels, words):
    f = push_text(f"zero{words}.txt", "\n".join(["0"] * words) + "\n")
    return "\n".join(f"dmi 0x{port:x} {s} {f}" for s in sels) + "\n"

def slot(st, wm):
    return st[(wm - 12) * SLOT:(wm - 11) * SLOT]

def written(b):
    idx = [i for i in range(0, len(b), 4) if b[i:i + 4] != b"\xa5\xa5\xa5\xa5"]
    return (idx[-1] + 4) if idx else 0

STATS = B_LSC + "\nstats 1\n"
bgcases = [("AWB BG", 0x8460, 0xbb00, 15, 0x20, ""), ("Tintless BG", 0x7e60, 0xba00, 14, 0x20, ""),
           ("HDR BE", 0x8260, 0xb800, 12, 0x1c, "reg 0x8264 0\n")]
awb_regions = None
for nm, b, wm, n, hi, pre in bgcases:
    r = run("st-" + nm.split()[0].lower(), STATS + bg(b, wm, hi=hi, pre=pre), stats=True, png=False)
    s = slot(r["st"], n) if r["st"] else b""
    size = written(s)
    regs = [struct.unpack_from("<4I4H", s, i * 24) for i in range(768)] if size >= 768 * 24 else []
    cnt_ok = bool(regs) and all(x[4] > 0 for x in regs)
    cen = regs[12 * 32 + 16] if regs else None
    check(f"stats {nm} (32x24 grid)", size == 768 * 24 and cnt_ok,
          f"{size} B; centre R,B,Gr,Gb means " + (str([round(cen[c] / max(cen[4 + c], 1)) for c in range(4)]) if cen else "-"))
    if nm == "AWB BG" and regs:
        awb_regions = regs

hist = [("BHIST", 0x8660, 0xbc00, 16, 0x8608, (1,), 1024, "reg 0x8660 0x1\n", 0xa),
        ("IHIST", 0x8e60, 0xbf00, 19, 0x8e08, (1, 2, 3, 4), 256, "reg 0x8e60 0x1\n", 8),
        ("HDR BHIST", 0x8060, 0xb900, 13, 0x8008, (1, 2, 3), 256, "reg 0x8060 0x1\n", 0xa)]
for nm, b, wm, n, port, sels, words, en, pk in hist:
    rec = (STATS + "reg 0x2c 0x78000400\n" + zero_dmi(port, sels, words) +
           f"reg 0x{b+8:x} 0\nreg 0x{b+0xc:x} 0x{(1733<<16)|2311:x}\n" + en +
           f"reg 0x{wm:x} 0x10001\nreg 0x{wm+0x18:x} {pk}\n")
    # HDR BHIST shares GRP5 with HDR BE: nothing else needed for data, done bit may not fire
    r = run("st-" + nm.replace(" ", "").lower(), rec, stats=True, png=False)
    s = slot(r["st"], n) if r["st"] else b""
    size = written(s)
    if nm == "IHIST":  # layout not confirmed: report u16 totals per quarter of what was written
        q = size // 4
        tot = [sum(struct.unpack_from(f"<{q//2}H", s, p * q)) for p in range(4)] if size else []
    else:
        cnt = size // 4
        tot = [sum(w & 0x1ffffff for w in struct.unpack_from(f"<{cnt}I", s))] if size else []
    check(f"stats {nm}", size > 0 and any(tot), f"{size} B written, bin totals {tot}")

rs = STATS + ("reg 0x8a68 0\nreg 0x8a6c 0x{:x}\nreg 0x8a70 0x{:x}\nreg 0x8a60 0x401\n"
      "reg 0xbd00 0x10001\nreg 0xbd18 8\n").format(15 | (1023 << 16), 287)
r = run("st-rs", rs, stats=True, png=False)
s = slot(r["st"], 17) if r["st"] else b""
size = written(s)
vals = struct.unpack_from(f"<{min(size, 16*1024*2)//2}H", s) if size else ()
check("stats RS (16x1024 row sums)", size > 0 and any(vals), f"{size} B, nonzero {sum(1 for v in vals if v)}")
cs = STATS + ("reg 0x8c68 0\nreg 0x8c6c 0x{:x}\nreg 0x8c70 0x{:x}\nreg 0x8c60 0xa01\n"
      "reg 0xbe00 0x10001\nreg 0xbe18 0xa\n").format(1151 | (3 << 16), 3 | (866 << 16))
r = run("st-cs", cs, stats=True, png=False)
s = slot(r["st"], 18) if r["st"] else b""
size = written(s)
vals = struct.unpack_from(f"<{size//2}H", s) if size else ()
check("stats CS (1152x4 column sums)", size > 0 and any(vals), f"{size} B, nonzero {sum(1 for v in vals if v)}")
results.append(("stats BF (autofocus)", "SKIP", "ROI/filter fields not decoded yet"))

# 8. Closed-loop auto white balance from AWB BG
if awb_regions:
    sb = sr = sg = 0
    for x in awb_regions:
        if min(x[4:]) == 0: continue
        rr, b, g1, g2 = (x[c] / x[4 + c] - 1024 for c in range(4))  # order R, B, Gr, Gb
        if max(b, rr, g1) > 14000 or min(b, rr, g1) < 64: continue  # skip clipped / black regions
        sb += b; sr += rr; sg += (g1 + g2) / 2
    gr, gb = sg / max(sr, 1), sg / max(sb, 1)
    wbr, wbb = min(int(gr * 1024), 8191), min(int(gb * 1024), 8191)
    awb = (f"reg 0x3868 0x{0x400 | (wbb << 16):x}\nreg 0x386c 0x{wbr:x}\n")
    r = run("awb-auto", B_LSC + "\n" + awb)
    a = png_rgb(r["png"])
    m = a["mean"]; spread = (max(m) - min(m)) / max(sum(m) / 3, 1)
    check("auto WB from AWB BG (grey world)", spread < 0.15,
          f"gains R {gr:.2f} B {gb:.2f}; image R/G/B {m[0]:.0f}/{m[1]:.0f}/{m[2]:.0f} spread {spread:.0%}")
    G_ST = G_ID.replace("gid.txt", "gst.txt")
    run("awb-auto-gamma", B_LSC + "\n" + awb + G_ST)

# 9. Two-frame capture
r = run("two-frames", B_CROP + "\nframes 2\n", png=False)
check("second frame (re-armed WMs)", clean(r["text"]), f"timeout={field(r['text'], 'timeout')} bus0={field(r['text'], 'bus0')}")

el = time.time() - t0
with open(os.path.join(OUT, "RESULTS.md"), "w", newline="\n") as f:
    f.write(f"# Titan480 IFE automated suite\n\n{time.strftime('%Y-%m-%d %H:%M')}, {el:.0f} s, "
            f"kernel {sh('uname -v').strip()}\n\n| Test | Result | Detail |\n|---|---|---|\n")
    for n, s, dt in results:
        f.write(f"| {n} | {s} | {dt} |\n")
print(f"done in {el:.0f} s: {sum(1 for x in results if x[1]=='PASS')} pass, "
      f"{sum(1 for x in results if x[1]=='FAIL')} fail, {sum(1 for x in results if x[1]=='SKIP')} skip")
