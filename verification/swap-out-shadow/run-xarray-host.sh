#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Inputs: prepared host XArray source mirror; exact before and after files;
# scratch extraction root for digest-verified Debian liburcu.
set -euo pipefail
fixture=$(cd "$(dirname "$0")" && pwd)
host=$(realpath "$1")
old=$(realpath "$2")
new=$(realpath "$3")
q=$(realpath "$4")/usr
cd "$host/tools/testing/radix-tree"
python3 "$fixture/generate-swap-host-fixture.py" "$old" "$new" "$PWD/swap-cache-probe.c"
export CFLAGS="-I$q/include -I$q/include/x86_64-linux-gnu"
export LIBRARY_PATH="$q/lib/x86_64-linux-gnu"
export LD_LIBRARY_PATH="$q/lib/x86_64-linux-gnu"
make -j2 SHIFT=6 'CORE_OFILES=xarray.o radix-tree.o idr.o linux.o test.o find_bit.o bitmap.o slab.o swap-cache-probe.o' xarray
ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 ./xarray
