#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Host test for the app store (store.c, CONTRACTS.md §11). Needs only a C compiler.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -std=c11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
	-I"$here/shim" -I"$here/../debug/tests/shim" -I"$here/../../../../launcher/tests/shim" \
	-I"$here/../../../include" "$here/test_store.c" "$here/../store.c" -o "$out/test"
"$out/test"
