#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
set -eu
L=/root/rom/lineage
N=$L/out/soong/ndk/sysroot
C=$L/out/soong/.intermediates/bionic/libc
A=android_arm64_armv8-2a-dotprod_cortex-a76
export PATH=$L/prebuilts/clang/host/linux-x86/clang-r596125/bin:$PATH
clang --target=aarch64-linux-android35 --sysroot="$N" -O2 -Wall -Werror -fPIE -pie \
 -fno-math-errno -nostdlib "$C/crtbegin_dynamic/$A/crtbegin_dynamic.o" "$(dirname "$0")/oneshot.c" \
 "$N/usr/lib/aarch64-linux-android/35/libc.so" "$N/usr/lib/aarch64-linux-android/35/libz.so" "$C/crtend_android/$A/crtend_android.o" \
 -o /root/rom/notes/isp480/isp480-oneshot
