#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Host tests for the sp-1ll engine sources (plain C, no Zephyr): the ADPCM codec against
# the shared vectors, and the Python mirror makes the same vectors; the engine; the effect DSP.
# Needs a C compiler. Prints the engine's host CPU per block and the effects' host cycles per
# frame (the -O3 builds). Any sanitizer report (UBSan "runtime error" included) stops the run
# and fails it (-fno-sanitize-recover).
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
	-I"$here/.." "$here/test_adpcm.c" "$here/../adpcm.c" -o "$out/test" -lm
"$out/test" "$here/vectors"
python3 "$here/gen_vectors.py" --check
# The engine core: no libm, no fused multiply-add (bit-identical on every target).
src="$here/../engine.c $here/../chord.c $here/../fx.c $here/../song.c $here/../adpcm.c $here/../live.c"
# Live input (USB audio in): drift loop, jitter, ring encode + partial decode, host stop.
cc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wshadow -Werror -O1 -ffp-contract=off \
	-fsanitize=address,undefined -fno-sanitize-recover=all -I"$here/.." "$here/test_live.c" \
	"$here/../live.c" "$here/../adpcm.c" -o "$out/live" -lm
"$out/live" > "$out/la.txt"
cat "$out/la.txt"
cc -std=c11 -D_DEFAULT_SOURCE -O3 -ffp-contract=off -I"$here/.." "$here/test_live.c" "$here/../live.c" \
	"$here/../adpcm.c" -o "$out/live3" -lm
if [ "$("$out/live3" | grep determinism)" != "$(grep determinism "$out/la.txt")" ]; then
	echo "FAIL: live -O1 and -O3 differ"
	exit 1
fi
# The tuning record and the ladders.
cc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wshadow -Werror -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
	-I"$here/.." "$here/test_tune.c" "$here/../tune.c" $src -o "$out/tune" -lm
"$out/tune"
cc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wshadow -Werror -O1 -ffp-contract=off \
	-fsanitize=address,undefined -fno-sanitize-recover=all -DENG_PROF -I"$here/.." "$here/test_engine.c" $src -o "$out/engine" -lm
"$out/engine" "$here/vectors" > "$out/a.txt" # not piped: its exit status counts
cat "$out/a.txt"
# Bit-identical across optimization levels: the same events give the same samples.
cc -std=c11 -D_DEFAULT_SOURCE -O3 -ffp-contract=off -DENG_PROF -I"$here/.." "$here/test_engine.c" $src \
	-o "$out/engine3" -lm
"$out/engine3" "$here/vectors" > "$out/b.txt"
if [ "$(grep determinism "$out/a.txt")" != "$(grep determinism "$out/b.txt")" ]; then
	echo "FAIL: -O1 and -O3 renders differ"
	exit 1
fi
echo "determinism: -O1 = -O3"
grep cpu "$out/b.txt"
# The effect DSP alone: responses, decay, envelopes, extremes; host cycles from the -O3 build.
cc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wshadow -Werror -O1 -ffp-contract=off \
	-fsanitize=address,undefined -fno-sanitize-recover=all -I"$here/.." "$here/test_fx.c" "$here/../fx.c" -o "$out/fx" -lm
"$out/fx" > "$out/fx.txt"
grep -v cpu "$out/fx.txt"
cc -std=c11 -D_DEFAULT_SOURCE -O3 -ffp-contract=off -I"$here/.." "$here/test_fx.c" "$here/../fx.c" \
	-o "$out/fx3" -lm
"$out/fx3" | grep cpu
# The chord sounds and theory: pitch, voicing, patterns, the shifter.
cc -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wshadow -Werror -O1 -ffp-contract=off \
	-fsanitize=address,undefined -fno-sanitize-recover=all -I"$here/.." "$here/test_chord.c" "$here/../chord.c" "$here/../fx.c" \
	-o "$out/chord" -lm
"$out/chord"
for f in engine chord fx live; do
	cc -std=c11 -Wall -Wextra -Werror -O2 -ffp-contract=off -fno-builtin -c "$here/../$f.c" \
		-o "$out/$f.o"
done
if nm "$out/engine.o" "$out/chord.o" "$out/fx.o" "$out/live.o" | grep -E ' U (sinf?|cosf?|powf?|expf?|logf?|sqrtf?|exp2f?|log2f?)$'; then
	echo "FAIL: libm in the engine"
	exit 1
fi
