#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Host tests for the sp-1ll engine sources (plain C, no Zephyr): the ADPCM codec against
# the shared vectors, and the Python mirror makes the same vectors. Needs a C compiler.
# Prints the engine's host CPU per block (the -O3 build).
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
	-I"$here/.." "$here/test_adpcm.c" "$here/../adpcm.c" -o "$out/test" -lm
"$out/test" "$here/vectors"
python3 "$here/gen_vectors.py" --check
# The engine core: no libm, no fused multiply-add (bit-identical on every target).
src="$here/../engine.c $here/../song.c $here/../adpcm.c"
cc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wshadow -Werror -O1 -ffp-contract=off \
	-fsanitize=address,undefined -I"$here/.." "$here/test_engine.c" $src -o "$out/engine"
"$out/engine" | tee "$out/a.txt"
# Bit-identical across optimization levels: the same events give the same samples.
cc -std=c11 -D_DEFAULT_SOURCE -O3 -ffp-contract=off -I"$here/.." "$here/test_engine.c" $src \
	-o "$out/engine3"
"$out/engine3" > "$out/b.txt"
if [ "$(grep determinism "$out/a.txt")" != "$(grep determinism "$out/b.txt")" ]; then
	echo "FAIL: -O1 and -O3 renders differ"
	exit 1
fi
echo "determinism: -O1 = -O3"
grep cpu "$out/b.txt"
cc -std=c11 -Wall -Wextra -Werror -O2 -ffp-contract=off -fno-builtin -c "$here/../engine.c" \
	-o "$out/e.o"
if nm "$out/e.o" | grep -E ' U (sinf?|cosf?|powf?|expf?|logf?|sqrtf?|exp2f?|log2f?)$'; then
	echo "FAIL: libm in the engine"
	exit 1
fi
