#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Recover individual CDM lists from a stock trace_printk recording."""
import argparse
from collections import defaultdict
from pathlib import Path
import re
import struct

RECORD = re.compile(
    r"IFEIQ ctx=(\d+) req=(\d+) init=([01]) list=(\d+) word=(\d+)/(\d+) value=([0-9a-fA-F]{8})\b"
)


def collect(lines):
    chunks = defaultdict(dict)
    lengths = {}
    for line in lines:
        match = RECORD.search(line)
        if not match:
            continue
        context, request, init, index, word, length = map(int, match.groups()[:6])
        key = (context, request, init, index)
        if not 0 <= word < length <= 4096 or lengths.setdefault(key, length) != length:
            raise ValueError(f"inconsistent word count for {key}")
        if word in chunks[key]:
            raise ValueError(f"duplicate word {word} for {key}")
        chunks[key][word] = int(match[7], 16)
    if not chunks:
        raise ValueError("no IFEIQ commands in trace")
    for key, words in chunks.items():
        if len(words) != lengths[key]:
            raise ValueError(f"missing words for {key}: {len(words)}/{lengths[key]}")
    return {key: struct.pack(f"<{len(words)}I", *(words[i] for i in range(len(words))))
            for key, words in chunks.items()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("output", type=Path, help="new output directory")
    args = parser.parse_args()
    try:
        with args.trace.open() as trace:
            chunks = collect(trace)
        args.output.mkdir()
        for (context, request, init, index), data in sorted(chunks.items()):
            name = f"ctx{context}-req{request}-init{init}-list{index}.cdm"
            (args.output / name).write_bytes(data)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print(f"Recovered {len(chunks)} complete CDM lists")


if __name__ == "__main__":
    main()
