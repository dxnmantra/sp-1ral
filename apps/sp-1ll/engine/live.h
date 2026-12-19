/*
 * sp-1ll live input: one stereo pair from a USB host (UAC1 adaptive, 48 kHz 16-bit) into a
 * live voice. Plain C, no Zephyr, no libm (the engine's rules).
 *
 *   USB thread: live_put() copies each packet into the jitter buffer (the voice's last 4 cache
 *     blocks: 512 frames, 10.7 ms) and stamps it with the app's cycle counter.
 *   audio thread, each block (live_claim): every frame that came in goes through the greedy
 *     IMA-ADPCM encoder into the ring (the voice's other cache blocks, the same block format as
 *     the songs); the fill (frames in - frames played, the last packet's frames extrapolated to
 *     the claim time) drives a PI loop that sets the reader's ratio 1 + e, |e| <= 500 ppm.
 *   live_render: the reader decodes the ring up to the encoder's write point (a partial block)
 *     and resamples at 1 + e (4-point Hermite), LIVE_TARGET frames behind the input.
 *
 * Host stop (no frame for LIVE_QUIET blocks), an underrun or a fill out of range: a 2 ms fade
 * out, then the reader waits for LIVE_TARGET new frames and fades in from there (the PI state
 * stays: the host's clock has not changed). Everything here is deterministic: the same
 * packets at the same stamps give the same samples.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SP1LL_LIVE_H_
#define SP1LL_LIVE_H_

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include "adpcm.h"

#define LIVE_JB      512u /* jitter buffer frames (4 cache blocks), a power of 2 */
#define LIVE_JB_BLKS 4
#define LIVE_TARGET  192  /* frames behind the input (4 ms) */
#define LIVE_MAXLAG  480  /* frames (10 ms): more than this behind, resync */
#define LIVE_QUIET   10   /* blocks without a frame (20 ms): the host stopped */
#define LIVE_PPM     500  /* the ratio's clamp */

/* The USB side's half (written by the USB thread, read by the audio thread). */
struct live_in {
	_Atomic(int16_t *) jb;  /* LIVE_JB interleaved frames; NULL = no live voice, drop */
	atomic_uint wr, rd;     /* frames written (USB), frames taken (audio); free-running */
	atomic_uint t;          /* the app's counter at the last write */
	atomic_uint busy;       /* the USB thread is inside live_put */
	atomic_uint over;       /* frames dropped: the buffer was full */
	atomic_uint idle;       /* frames dropped: no live voice (not taken) */
	atomic_uint gain;       /* Feature Unit volume x mute, Q16 (65536 = 0 dB) */
};

struct live {
	struct live_in in;
	/* the ring: blocks 0..nring-1 of the voice's cache */
	uint8_t (*ring)[ADPCM_BLOCK];
	int nring;
	struct adpcm_enc enc;
	int eslot;              /* the ring block the encoder writes */
	int64_t E;              /* frames encoded (stream frames) */
	/* the reader */
	int16_t *dec;           /* ADPCM_FRAMES decoded frames (the voice's buffer) */
	struct adpcm_dec ds;
	int64_t dec_f0;         /* the decoded block's first stream frame, -1 = none */
	int dec_slot;
	int64_t P;              /* stream frame of h[1] */
	uint32_t frac;
	uint64_t inc;           /* Q32.32 stream frames per output frame */
	float h[4][2];
	float uf, ufd, g0, g1;  /* the fade, the Feature Unit gain at block start / end */
	/* the PI loop */
	float fl, I, e;
	uint8_t st;             /* LIVE_OFF, LIVE_WAIT (silent, waiting for the fill), LIVE_RUN */
	uint8_t quiet;
	int64_t E0;             /* WAIT: frames encoded when the wait began */
	float hz;               /* the counter's rate */
	/* stats */
	uint32_t under, stops, resyncs;
};
enum { LIVE_OFF, LIVE_WAIT, LIVE_RUN };

/* USB thread: n interleaved frames of one packet at counter `now`. Dropped (counted) when no
 * live voice holds the buffer or it has no room.
 */
void live_put(struct live_in *in, const int16_t *pcm, unsigned n, uint32_t now);

/* Audio thread. start: take a voice's cache (ncache blocks: the ring, then LIVE_JB_BLKS for
 * the jitter buffer) and its decode buffer; hz = the stamps' counter rate. stop: hand the
 * buffer back; the voice is free once live_idle().
 */
void live_start(struct live *l, uint8_t (*cache)[ADPCM_BLOCK], int ncache, int16_t *dec, float hz);
void live_stop(struct live *l);
bool live_idle(const struct live *l);
/* Once a block, before live_render: encode what came in, the host-stop check, the PI loop. */
void live_claim(struct live *l, uint32_t now);
/* n frames, x g[i], added into l / r. */
void live_render(struct live *l, const float *g, float *L, float *R, int n);
/* A 2 ms fade out now (a release, a move), live_silent once it is done; it stays silent until
 * live_resume (then LIVE_TARGET new frames and a fade in).
 */
void live_fade(struct live *l);
bool live_silent(const struct live *l);
void live_resume(struct live *l);

#endif /* SP1LL_LIVE_H_ */
