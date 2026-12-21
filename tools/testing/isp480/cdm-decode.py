#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""List register writes from a saved, flat Qualcomm CDM register-command buffer."""
import argparse
from pathlib import Path
import struct


def decode(data):
    if not data or len(data) % 4:
        raise ValueError("expected a nonempty, word-aligned buffer")
    words = struct.unpack(f"<{len(data) // 4}I", data)
    pos = 0
    base = 0
    while pos < len(words):
        header = words[pos]
        pos += 1
        command = header >> 24
        if command == 8:
            base = header & 0xffffff
            yield base, None, None
            continue
        count = header & 0xffff
        if command not in (3, 4):
            raise ValueError(f"unsupported command {command:#x} at word {pos - 1}")
        if not count or header & 0xff0000:
            raise ValueError(f"invalid write header at word {pos - 1}")
        size = 1 + count if command == 3 else 2 * count
        if pos + size > len(words):
            raise ValueError(f"truncated register command at word {pos - 1}")
        if command == 3:
            writes = ((words[pos] + 4 * i, words[pos + 1 + i]) for i in range(count))
        else:
            writes = ((words[pos + 2 * i], words[pos + 2 * i + 1]) for i in range(count))
        for offset, value in writes:
            if offset > 0xffffff or offset % 4:
                raise ValueError(f"invalid register offset {offset:#x}")
            yield base, offset, value
        pos += size


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("buffer", type=Path)
    args = parser.parse_args()
    try:
        records = list(decode(args.buffer.read_bytes()))
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    for base, offset, value in records:
        if offset is None:
            print(f"base {base:#08x}")
        else:
            print(f"{base:#08x} + {offset:#08x} = {value:#010x}")


if __name__ == "__main__":
    main()
