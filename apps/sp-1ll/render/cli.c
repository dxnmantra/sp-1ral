/*
 * sp1ll-render: a jam from a card image (the sim's emmc.img, or a dump) to a WAV.
 *
 *   sp1ll-render <card.img> <jam lba> <jam blocks> <out.wav> [out.adpcm]
 *
 * Prints the replay's checkpoints; exit 0 only when every one matched. out.adpcm: the replay's
 * blocks through the device's master record encoder (512 B ADPCM blocks), byte for byte what a
 * recording of the jam holds when device and host render alike.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <stdlib.h>
#include "engine.h"
#include "render.h"

static FILE *card;

int sp1ll_card_read(uint32_t lba, uint32_t n, uint8_t *dst)
{
	return fseeko(card, (off_t)lba * 512, SEEK_SET) || fread(dst, 512, n, card) != n;
}

static void le(uint8_t *p, uint32_t v, int n)
{
	for (int i = 0; i < n; i++) {
		p[i] = (uint8_t)(v >> 8 * i);
	}
}

int main(int argc, char **argv)
{
	static int16_t out[ENG_BLOCK * 2];
	uint8_t h[44] = "RIFF....WAVEfmt ";
	uint32_t s[8], frames = 0;
	int rc;

	if (argc < 5 || argc > 6 || !(card = fopen(argv[1], "rb"))) {
		fprintf(stderr, "usage: sp1ll-render <card.img> <jam lba> <jam blocks> <out.wav> "
				"[out.adpcm]\n");
		return 2;
	}
	FILE *w = fopen(argv[4], "wb"), *a = argc == 6 ? fopen(argv[5], "wb") : NULL;

	if (argc == 6 && !a) {
		fprintf(stderr, "%s: cannot write\n", argv[5]);
		return 2;
	}

	if (!w || sp1ll_render_begin((uint32_t)strtoul(argv[2], NULL, 0),
				     (uint32_t)strtoul(argv[3], NULL, 0))) {
		fprintf(stderr, "not a jam\n");
		return 1;
	}
	fwrite(h, 1, 44, w);
	do {
		rc = sp1ll_render_step(out);
		if (a && sp1ll_render_adpcm()) {
			fwrite(sp1ll_render_adpcm(), 1, 512, a);
		}
		if (rc == 0) {
			fwrite(out, 4, ENG_BLOCK, w);
			frames += ENG_BLOCK;
		}
	} while (rc == 0);
	if (a) {
		fclose(a);
	}
	le(h + 4, 36 + frames * 4, 4);
	le(h + 16, 16, 4);
	le(h + 20, 1, 2);
	le(h + 22, 2, 2);
	le(h + 24, ENG_RATE, 4);
	le(h + 28, ENG_RATE * 4, 4);
	le(h + 32, 4, 2);
	le(h + 34, 16, 2);
	memcpy(h + 36, "data", 4);
	le(h + 40, frames * 4, 4);
	fseek(w, 0, SEEK_SET);
	fwrite(h, 1, 44, w);
	fclose(w);
	sp1ll_render_stats(s);
	printf("jam %u: %u frames, %u checkpoints, %u bad (first at block %u), snaps %u, late %u, "
	       "underruns %u\n", s[7], frames, s[0], s[1], s[2], s[3], s[4], s[5]);
	return rc < 0 || s[1] ? 1 : 0;
}
