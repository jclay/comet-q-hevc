#!/bin/sh
# Cross-compile the snapshot helpers for the Comet Q (32-bit ARM hard-float, glibc 2.25).
# Needs Zig 0.14.1 (https://ziglang.org/download/) and curl. Headers are fetched, not redistributed.
set -eu
REV=d19bff792634541cfa927879b74a888371ca01c8
BASE=https://raw.githubusercontent.com/AXERA-TECH/ax620e_bsp_sdk/$REV/msp/out/arm_uclibc/include
mkdir -p out/inc
for n in base_type codec_comm global_type ivps_api ivps_type pool_type sys_api venc_api venc_comm venc_rc; do
  [ -f out/inc/ax_$n.h ] || curl -fsSL "$BASE/ax_$n.h" -o out/inc/ax_$n.h
done
CC="${ZIG:-zig} cc -target arm-linux-gnueabihf.2.25 -mcpu=cortex_a7 -I out/inc -O2 -Wall -Werror -s -ldl -lpthread"
$CC -shared -fPIC gate.c -o out/gate.so
$CC still.c -o out/still
ls -l out/gate.so out/still
