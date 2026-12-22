#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# The jam renderer: the host CLI (<out>/sp1ll-render) and the studio's wasm
# (tools/web/sp-1ll/render.wasm; clang + wasm-ld, freestanding). Same flags as the engine tests'
# determinism build: -O1 -ffp-contract=off.
#   build.sh [out dir]   (default: a temp dir; prints the CLI path)
set -e
here=$(cd "$(dirname "$0")" && pwd)
eng="$here/../engine"
out=${1:-$(mktemp -d)}
src="$eng/engine.c $eng/chord.c $eng/fx.c $eng/song.c $eng/adpcm.c $eng/tune.c $eng/live.c $eng/wash.c $here/render.c"
cc -std=c11 -DSP1LL_TAPS -D_DEFAULT_SOURCE -D_FILE_OFFSET_BITS=64 -Wall -Wextra -Werror -O1 -ffp-contract=off \
	-include string.h -I"$eng" -I"$here" $src "$here/cli.c" -o "$out/sp1ll-render"
clang --target=wasm32 -DSP1LL_TAPS -nostdlib -ffreestanding -mbulk-memory -std=c11 -O1 -ffp-contract=off \
	-Wall -Wextra -Werror -I"$here/wasm" -I"$eng" -I"$here" -Wl,--no-entry -Wl,--export=sp1ll_render_begin -Wl,--export=sp1ll_bake_par \
	-Wl,--export=sp1ll_wash_par -Wl,--export=sp1ll_wash_in -Wl,--export=sp1ll_wash_stem -Wl,--export=sp1ll_wash_master -Wl,--export=sp1ll_wash_at -Wl,--export=sp1ll_wash_cut -Wl,--export=sp1ll_wash_cut_run -Wl,--export=sp1ll_wash_rest \
	-Wl,--export=sp1ll_wash_out -Wl,--export=sp1ll_wash_bake -Wl,--export=sp1ll_wash_begin -Wl,--export=sp1ll_wash_run \
	-Wl,--export=sp1ll_bake_buf -Wl,--export=sp1ll_bake_begin -Wl,--export=sp1ll_bake_run \
	-Wl,--export=sp1ll_render_next -Wl,--export=sp1ll_render_out -Wl,--export=sp1ll_render_stat \
	-Wl,--export=sp1ll_render_adpcm -Wl,--export=sp1ll_render_rerec -Wl,--export=sp1ll_render_drain \
	-Wl,--export=sp1ll_render_logbuf -Wl,--export=sp1ll_render_ost -Wl,--export=sp1ll_render_clock \
	-Wl,--export=sp1ll_render_snap -Wl,--export=sp1ll_render_size -Wl,--export=sp1ll_render_taps \
		-Wl,--export=sp1ll_live_begin -Wl,--export=sp1ll_live_wash -Wl,--export=sp1ll_live_set -Wl,--export=sp1ll_live_ev -Wl,--export=sp1ll_live_hdr \
		-Wl,--export=sp1ll_live_buf -Wl,--export=sp1ll_live_next -Wl,--export=sp1ll_live_stat \
	-Wl,--import-undefined \
	-Wl,--allow-undefined -Wl,-z,stack-size=65536 -Wl,--initial-memory=12582912 \
	$src -o "$out/render.wasm"
echo "$out/sp1ll-render"
