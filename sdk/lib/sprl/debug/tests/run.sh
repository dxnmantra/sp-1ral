#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Host test for the crash dump header/CRC (CONTRACTS.md §8). Needs only a C compiler.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -std=c11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
	-I"$here/shim" -I"$here/../../../../../launcher/tests/shim" -I"$here/../../../../include" \
	"$here/test_dump.c" "$here/../dump_fmt.c" -o "$out/test"
"$out/test"
