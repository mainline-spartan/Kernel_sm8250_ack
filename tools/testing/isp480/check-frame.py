# SPDX-License-Identifier: GPL-2.0
"""Compare one WM10 dump against a packed OV64B RDI frame of the same scene."""
import argparse
import array
from pathlib import Path
import sys

WIDTH, HEIGHT = 2048, 1536
X, Y = 1288, 966
RDI_STRIDE = 5792


def compare(rdi, pix):
    if len(rdi) != RDI_STRIDE * 3468 or len(pix) != WIDTH * HEIGHT * 2:
        raise ValueError("expected one padded 4624x3468 RDI and one 2048x1536 RAW_DUMP")
    words = array.array('H', pix)
    if sys.byteorder == 'big':
        words.byteswap()
    if max(words) > 1023:
        raise ValueError("upper six bits set in RAW_DUMP")
    if min(words) == max(words):
        raise ValueError("constant frame cannot verify geometry")
    diff = peak = count = 0
    for row in range(HEIGHT):
        offset = (Y + row) * RDI_STRIDE + X // 4 * 5
        out = row * WIDTH
        for pos in range(offset, offset + WIDTH // 4 * 5, 5):
            low = rdi[pos + 4]
            for i in range(4):
                value = (rdi[pos + i] << 2) | ((low >> (2 * i)) & 3)
                error = abs(words[out] - value)
                diff += error
                peak = max(peak, error)
                count += error != 0
                out += 1
    return count, diff / len(words), peak


def selftest():
    src = bytearray(RDI_STRIDE * 3468)
    dst = bytearray(WIDTH * HEIGHT * 2)
    for row in range(HEIGHT):
        for group in range(WIDTH // 4):
            pos = (row + 966) * 5792 + 1610 + group * 5
            base = (row + group * 7) & 255
            src[pos:pos + 5] = bytes([base, base, base, base, 0xe4])
            for i in range(4):
                index = row * 4096 + group * 8 + i * 2
                dst[index:index + 2] = (base * 4 + i).to_bytes(2, 'little')
    assert compare(src, dst) == (0, 0, 0)
    dst[-2] ^= 1
    assert compare(src, dst) == (1, 1 / (WIDTH * HEIGHT), 1)
    dst[-1] |= 0x80
    try:
        compare(src, dst)
    except ValueError as exc:
        assert 'upper six' in str(exc)
    else:
        raise AssertionError("invalid high bit accepted")
    print("PASS synthetic crop, RAW10 unpack, single-bit mismatch and alignment")


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--selftest', action='store_true')
    parser.add_argument('--exact', action='store_true', help='require identical samples')
    parser.add_argument('frames', nargs='*', type=Path, metavar='FRAME')
    args = parser.parse_args()
    if args.selftest:
        selftest()
    elif len(args.frames) == 2:
        try:
            mismatch, mean, maximum = compare(*(p.read_bytes() for p in args.frames))
        except (ValueError, OSError) as exc:
            parser.error(str(exc))
        print(f'differing samples={mismatch} MAE={mean:.6f} peak={maximum}')
        sys.exit(int(args.exact and mismatch != 0))
    else:
        parser.error("supply RDI.raw then WM10.raw or --selftest")
