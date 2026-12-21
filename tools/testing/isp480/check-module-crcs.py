#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import collections
from pathlib import Path
import re
import subprocess

parser=argparse.ArgumentParser()
parser.add_argument("kernel", type=Path)
parser.add_argument("modules", type=Path)
args=parser.parse_args()
mods=sorted(args.modules.glob("*.ko"))
assert mods

def exports(binary):
    out=subprocess.check_output(["llvm-nm","--defined-only",str(binary)], text=True)
    return {name:int(address,16)&0xffffffff for address,name in
            re.findall(r"^([0-9a-fA-F]+) [Aa] __crc_(\S+)$",out,re.M)}

if args.kernel.name == "Module.symvers":
    kernel = {}
    for line in args.kernel.read_text().splitlines():
        crc, symbol, owner, *_ = line.split()
        if owner == "vmlinux" and int(crc, 16):
            kernel[symbol] = int(crc, 16)
else:
    kernel = exports(args.kernel)
assert kernel, "no absolute kernel export CRCs found"
providers=collections.defaultdict(list)
for module in mods:
    for symbol,crc in exports(module).items():
        providers[symbol].append((module.name,crc))

missing=set()
mismatch=set()
hits=0
for module in mods:
    output=subprocess.check_output(["modprobe","--show-modversions",str(module)],text=True)
    imports=[(int(crc,16),symbol) for crc,symbol in (line.split() for line in output.splitlines())]
    assert imports,module
    for expected,symbol in imports:
        if symbol in kernel:
            choices={kernel[symbol]}
        else:
            choices={crc for owner,crc in providers[symbol] if owner!=module.name}
        if not choices:
            missing.add(symbol)
        elif choices!={expected}:
            mismatch.add((symbol,expected,tuple(sorted(choices))))
        else:
            hits+=1
print(f"{len(mods)} modules, {hits} matching imports, {len(missing)} missing symbols, {len(mismatch)} CRC mismatches")
for symbol in sorted(missing):
    print("missing",symbol)
for symbol,expected,choices in sorted(mismatch):
    print("mismatch",symbol,hex(expected),*[hex(c) for c in choices])
raise SystemExit(bool(missing or mismatch))
