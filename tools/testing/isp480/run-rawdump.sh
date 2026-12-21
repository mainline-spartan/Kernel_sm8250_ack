#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
set -eu
cd "$(dirname "$0")/../../.."
C=drivers/media/platform/qcom/camss
T=tools/testing/isp480
tmp=$(mktemp -d)
trap 'rm -f "$tmp/rawdump-under-test.inc" "$tmp/rawdump"; rmdir "$tmp"' EXIT
sed -e '/^#include <linux\/iopoll.h>/d' -e '/^#include "camss.h"/d' \
    "$C/camss-rawdump-480.c" > "$tmp/rawdump-under-test.inc"
gcc -std=gnu11 -Wall -Wextra -Werror -fsanitize=undefined -fno-sanitize-recover=all \
    -I"$tmp" -I"$C" "$T/rawdump.c" -o "$tmp/rawdump"
"$tmp/rawdump"
