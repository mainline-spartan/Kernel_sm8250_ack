#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Print the offline VFE480 FULL write-master layout for a linear NV12 frame."""
import argparse

def planes(width, height, stride, iova, capacity):
    if not (0 < width <= 4096 and 0 < height <= 4096
            and width % 4 == 0 and height % 2 == 0):
        raise ValueError("unsupported crop geometry")
    if stride < width or stride % 16 or iova <= 0 or iova % 16:
        raise ValueError("invalid pitch or DMA alignment")
    y_bytes = stride * height
    total = y_bytes + y_bytes // 2
    if capacity < total or iova + total > 1 << 32:
        raise ValueError("output exceeds allocation or DMA aperture")
    return [(0xac00, iova, height, y_bytes),
            (0xad00, iova + y_bytes, height // 2, y_bytes // 2)]

def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("iova", type=lambda v: int(v, 0))
    p.add_argument("capacity", type=lambda v: int(v, 0))
    args = p.parse_args()
    width, height, stride = 2048, 1536, 2048
    try:
        layout = planes(width, height, stride, args.iova, args.capacity)
    except ValueError as exc:
        p.error(str(exc))
    for base, addr, rows, size in layout:
        print(f"{base:#06x} addr={addr:#010x} geometry={rows << 16 | width:#010x}"
              f" stride={stride} increment={size} packer=3")
    print("FULL composite group 0, BUS status bit 6")

if __name__ == "__main__":
    main()
