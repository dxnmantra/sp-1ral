#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Host tests for the app store (store.c, CONTRACTS.md §11), the eMMC write windows +
# song region bounds (emmc_win.c, sprl/song.h, §12) and the kit's exit / restart gestures
# (gesture.c), the eMMC data block CRC table (emmc_crc.h), the console boot line (concmd.c)
# and the status patterns (status_pat.c, §13). Needs only a C compiler.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -std=c11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
	-I"$here/shim" -I"$here/../debug/tests/shim" -I"$here/../../../../launcher/tests/shim" \
	-I"$here/../../../include" "$here/test_store.c" "$here/../store.c" -o "$out/test"
"$out/test"
cc -std=c11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
	-I"$here/shim" -I"$here/../debug/tests/shim" -I"$here/../../../../launcher/tests/shim" \
	-I"$here/../../../include" "$here/test_emmc_win.c" "$here/../emmc_win.c" -o "$out/win"
"$out/win"
cc -std=c11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
	"$here/test_gesture.c" "$here/../gesture.c" -o "$out/gesture"
"$out/gesture"
cc -std=c11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
	"$here/test_emmc_crc.c" -o "$out/crc"
"$out/crc"
cc -std=c11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
	-I"$here/../debug/tests/shim" -I"$here/../../../../launcher/tests/shim" \
	-I"$here/../../../include" "$here/test_concmd.c" "$here/../concmd.c" -o "$out/concmd"
"$out/concmd"
cc -std=c11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
	-I"$here/../../../include" "$here/test_status.c" "$here/../status_pat.c" -o "$out/status"
"$out/status"
