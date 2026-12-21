"""Titan 480 LSC40 recipe generator (port of camera.qcom.so 0x597190 + 0x591850/0x51cad0).

  lsc480.py geom W H                       print the grid geometry
  lsc480.py test OUTDIR CH GAIN            all gains 1.0, channel CH (0..3) = GAIN
  lsc480.py flat OUTDIR RAW.bin [STRENGTH] flat-field gains from a 16-bit Bayer dump (2048x1536)

Writes OUTDIR/lsc.txt (recipe fragment: config regs + 3 dmi lines) and lut1..3.txt.
Gains are Q10 13-bit (1.0 = 1024). LUT1 = ch0 | ch1 << 13, LUT2 = ch3 | ch2 << 13.
Channel order (CamX): 0 R, 1 Gr, 2 Gb, 3 B.
"""
import math
import os
import struct
import sys


def blocks(W, H):
    w, h = W >> 1, H >> 1
    nh, nv, s = 16, 12, 4
    while True:
        if s:
            s -= 1
        else:
            if nh < 9 or nv < 7:
                raise SystemExit("no LSC grid fits")
            nh, nv, s = nh - 4, nv - 3, 3
        bw = (w - 1 + nh) // nh
        bh = (h - 1 + nv) // nv
        sw = (bw + (1 << s) - 1) >> s
        sh = (bh + (1 << s) - 1) >> s
        bw, bh = sw << s, sh << s
        ex, ey = bw * nh - w, bh * nv - h
        if ey >= bh or ex >= bw or sh < 9 or sw < 9 or bw < 0x12 or bh < 9:
            continue
        xo = (ex + 1) >> 1
        if bw - xo < 0x12:
            continue
        if sw - (xo % sw) < 9:
            continue
        return dict(N=1 << s, xoff=(ex + 1) >> 1, yoff=(ey + 1) >> 1, sw=sw, sh=sh,
                    nh=nh, nv=nv, w=w, h=h)


def clamp(v, lo, hi):
    return max(lo, min(hi, v))


def regs(g):
    N, sw, sh = g["N"], g["sw"], g["sh"]
    subw = clamp(sw - 1, 8, 0x7ff)
    subh = clamp(sh - 1, 8, 0x3ff)
    blkw = clamp(sw * N - 1, 0x11, 0x7ff)
    blkh = clamp(sh * N - 1, 8, 0x3ff)
    xinv = clamp(0x100000 // (subw + 1), 0x200, 0x1c71c)
    yinv = clamp(0x100000 // (subh + 1), 0x400, 0x1c71c)
    xs, ys = g["xoff"] // (subw + 1), g["yoff"] // (subh + 1)
    lx = clamp(round(xs / N), 0, 0x3f) if xs else 0
    ly = clamp(round(ys / N), 0, 0x3f) if ys else 0
    bx = min(xs & (N - 1), 7) if xs & (N - 1) else 0
    by = min(ys & (N - 1), 7) if ys & (N - 1) else 0
    px = clamp(g["xoff"] - xs * (subw + 1), 0, 0x7ff)
    py = clamp(g["yoff"] - ys * (subh + 1), 0, 0x3ff)
    pyi = clamp(py * yinv, 0, 0xfffff)
    log2n = int(math.log2(N) + 0.5)
    cfg = 1 | (log2n << 12) | (lx << 16) | (ly << 20) | (bx << 24) | (by << 28)
    return [
        (0x3658, 0), (0x365c, 0),
        (0x3668, (g["nh"] - 1) | ((g["nv"] - 1) << 4)),
        (0x366c, blkw | (blkh << 16)),
        (0x3670, subw | (xinv << 12)),
        (0x3674, subh | (yinv << 12)),
        (0x3678, px | (py << 16)),
        (0x367c, 0), (0x3680, pyi),
        (0x3684, 0), (0x3688, 0), (0x368c, 0), (0x3690, 0),
    ], cfg


def write(outdir, g, gains):
    """gains[c][j][i], c 0..3, j 0..nv, i 0..nh, float."""
    os.makedirs(outdir, exist_ok=True)
    q = lambda v: clamp(int(round(v * 1024)), 0, 0x1fff)
    l1, l2, l3 = [], [], []
    for j in range(g["nv"] + 1):
        for i in range(g["nh"] + 1):
            r, gr, gb, b = (q(gains[c][j][i]) for c in range(4))
            l1.append(r | gr << 13)
            l2.append(b | gb << 13)
            l3.append(0)
    for n, lut in ((1, l1), (2, l2), (3, l3)):
        with open(f"{outdir}/lut{n}.txt", "w") as f:
            f.write("\n".join(f"{v:#x}" for v in lut) + "\n")
    rl, cfg = regs(g)
    with open(f"{outdir}/lsc.txt", "w") as f:
        f.write(f"# LSC40 geometry {g}\n")
        for o, v in rl:
            f.write(f"reg {o:#x} {v:#x}\n")
        base = "/data/local/tmp/" + os.path.basename(outdir.rstrip("/"))
        for n in (1, 2, 3):
            f.write(f"dmi 0x3608 {n} {base}/lut{n}.txt\n")
        f.write(f"reg 0x3660 {cfg:#x}\n")


def flat(raw, g, strength, W=2048, H=1536):
    """Per-channel grid gains from a BGGR 16-bit dump; G normalised to the centre."""
    d = open(raw, "rb").read(W * H * 2)
    px = struct.unpack(f"<{W * H}H", d)
    # BGGR: (0,0) B, (0,1) Gb, (1,0) Gr, (1,1) R; channel images are w x h.
    pos = {0: (1, 1), 1: (1, 0), 2: (0, 1), 3: (0, 0)}
    # LSC runs before black removal (WB13 offsets), so it scales black too:
    # flatten the raw totals, black included, and the signal comes out flat.
    blk = 0.0
    gains = []
    for c in range(4):
        oy, ox = pos[c]
        grid = []
        for j in range(g["nv"] + 1):
            row = []
            for i in range(g["nh"] + 1):
                cx = i * g["sw"] * g["N"] - g["xoff"]
                cy = j * g["sh"] * g["N"] - g["yoff"]
                cx, cy = clamp(cx, 8, g["w"] - 9), clamp(cy, 8, g["h"] - 9)
                acc = n = 0
                for y in range(cy - 8, cy + 8, 2):
                    for x in range(cx - 8, cx + 8, 2):
                        acc += (px[(2 * y + oy) * W + 2 * x + ox] & 0x3ff) - blk
                        n += 1
                row.append(max(acc / n, 1.0))
            grid.append(row)
        gains.append(grid)
    # Normalise every channel to its own centre: colour balance stays with WB13.
    out = []
    for c in range(4):
        m = gains[c][g["nv"] // 2][g["nh"] // 2]
        out.append([[1 + strength * (m / v - 1) for v in r] for r in gains[c]])
    return out


def main():
    g = blocks(2048, 1536)
    if sys.argv[1] == "geom":
        g = blocks(int(sys.argv[2]), int(sys.argv[3]))
        print(g)
        for o, v in regs(g)[0]:
            print(f"{o:#x} {v:#x}")
        print(f"cfg {regs(g)[1]:#x}")
    elif sys.argv[1] == "test":
        ch, gain = int(sys.argv[3]), float(sys.argv[4])
        gains = [[[gain if c == ch else 1.0 for _ in range(g["nh"] + 1)]
                  for _ in range(g["nv"] + 1)] for c in range(4)]
        write(sys.argv[2], g, gains)
    elif sys.argv[1] == "flat":
        s = float(sys.argv[4]) if len(sys.argv) > 4 else 1.0
        W, H = (int(sys.argv[5]), int(sys.argv[6])) if len(sys.argv) > 6 else (2048, 1536)
        g = blocks(W, H)
        gains = flat(sys.argv[3], g, s, W, H)
        for c in range(4):
            print(c, " ".join(f"{v:.2f}" for v in (gains[c][0][0], gains[c][6][8], gains[c][12][16])))
        write(sys.argv[2], g, gains)


main()
