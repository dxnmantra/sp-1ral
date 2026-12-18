#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Host tests for the sp-1ll engine sources (plain C, no Zephyr): the ADPCM codec against
# the shared vectors, and the Python mirror makes the same vectors. Needs a C compiler.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
	-I"$here/.." "$here/test_adpcm.c" "$here/../adpcm.c" -o "$out/test" -lm
"$out/test" "$here/vectors"
python3 "$here/gen_vectors.py" --check
