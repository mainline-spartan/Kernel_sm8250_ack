#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
import argparse
from pathlib import Path
import subprocess,tempfile
parser = argparse.ArgumentParser(description="Verify signed vendor modules with the stock public certificate")
parser.add_argument("certificate", type=Path)
parser.add_argument("modules", type=Path)
args = parser.parse_args()
modules = sorted(args.modules.glob("*.ko"))
assert modules
magic=b"~Module signature appended~\n"
with tempfile.TemporaryDirectory() as t:
    tmp=Path(t)
    for mod in modules:
        b=mod.read_bytes()
        assert b.endswith(magic),mod
        end=len(b)-len(magic)
        n=int.from_bytes(b[end-4:end],"big")
        assert 0<n<=end-12,mod
        (tmp/"payload").write_bytes(b[:end-12-n])
        (tmp/"sig.der").write_bytes(b[end-12-n:end-12])
        subprocess.run(["openssl","cms","-verify","-binary","-inform","DER","-in",
                        str(tmp/"sig.der"),"-certfile",str(args.certificate),
                        "-noverify","-nointern","-content",str(tmp/"payload"),
                        "-out","/dev/null"],check=True,stdout=subprocess.DEVNULL,
                       stderr=subprocess.PIPE)
print(f"{len(modules)} F.24 vendor module signatures verified with stock boot certificate")
