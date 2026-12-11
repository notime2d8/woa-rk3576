#!/bin/bash
# Host tests for the H5 link layer, the Realtek firmware handling and the
# bring-up sequence. Regenerates the reference streams with h5ref.py (an
# independent Python implementation), then builds the C sources the driver
# uses (h5.c, rtlfw.c, rtkboot.c) with clang and ASan/UBSan and
# runs them against those streams and a simulated RTL8852BS.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
top="$(dirname "$here")"
src="$top"
fw="$top/firmware/rtl8852bs_fw.bin"
cfg="$top/firmware/rtl8852bs_config.bin"
cc="${CC:-/usr/lib/llvm-22/bin/clang}"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT

python3 -I "$here/h5ref.py" "$fw" "$cfg" "$here/captures"
"$cc" -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$src" "$here/test_rtkh5bt.c" "$src/h5.c" "$src/rtlfw.c" "$src/rtkboot.c" -o "$out/test_rtkh5bt"
"$out/test_rtkh5bt" "$here/captures" "$fw" "$cfg"
