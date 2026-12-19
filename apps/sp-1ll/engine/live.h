/*
 * sp-1ll live input: one stereo pair from a USB host (UAC1 adaptive, 48 kHz 16-bit) into a
 * live voice. Plain C, no Zephyr, no libm (the engine's rules).
 *
 *   USB thread: live_put() copies each packet into the jitter buffer (512 frames, 10.7 ms:
 *     4 cache blocks of a free voice) and stamps it with the app's cycle counter.
 *   audio thread, each block (live_claim): the fill (frames in - frames played, the last
 *     packet's frames extrapolated to the claim time) drives a PI loop that sets the reader's
 *     ratio 1 + e, |e| <= 500 ppm; the reader's oldest frame is handed back to the USB side.
 *   live_render: the reader plays the jitter buffer's PCM directly at 1 + e, LIVE_TARGET
 *     frames behind the input (linear interpolation: the ratio stays within 500 ppm of 1, so
 *     it moves slowly through a frame; no ADPCM round trip, about a 1.0x voice's cost).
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

#define LIVE_JB      512u /* jitter buffer frames (4 cache blocks), a power of 2 */
#define LIVE_JB_BLKS 4
#define LIVE_TARGET  192  /* frames behind the input (4 ms) */
#define LIVE_MAXLAG  480  /* frames (10 ms): more than this behind, resync */
#define LIVE_QUIET   10   /* blocks without a frame (20 ms): the host stopped */
#define LIVE_PPM     500  /* the ratio's clamp */

/* The USB side's half (written by the USB thread, read by the audio thread). */
struct live_in {
	_Atomic(int16_t *) jb;  /* LIVE_JB interleaved frames; NULL = no live voice, drop */
	atomic_uint wr, rd;     /* frames written (USB), the reader's oldest frame (audio); free-running */
	atomic_uint t;          /* the app's counter at the last write */
	atomic_uint busy;       /* the USB thread is inside live_put */
	atomic_uint over;       /* frames dropped: the buffer was full */
	atomic_uint idle;       /* frames dropped: no live voice (not taken) */
	atomic_uint gain;       /* Feature Unit volume x mute, Q16 (65536 = 0 dB) */
};

struct live {
	struct live_in in;
	const int16_t *jb;      /* the jitter buffer (in.jb while a voice holds it) */
	int64_t E;              /* frames written (stream frames, in.wr extended) */
	/* the reader */
	int64_t P;              /* stream frame of h[0] */
	uint32_t frac;
	uint64_t inc;           /* Q32.32 stream frames per output frame */
	float h[2][2];          /* frames P, P + 1 */
	float uf, ufd, g0, g1;  /* the fade, the Feature Unit gain at block start / end */
	/* the PI loop */
	float fl, I, e;
	uint8_t st;             /* LIVE_OFF, LIVE_WAIT (silent, waiting for the fill), LIVE_RUN */
	uint8_t quiet;
	int64_t E0;             /* WAIT: frames written when the wait began */
	unsigned ov;            /* in.over at the last claim */
	float hz;               /* the counter's rate */
	/* stats */
	uint32_t under, stops, resyncs;
};
enum { LIVE_OFF, LIVE_WAIT, LIVE_RUN };

/* USB thread: n interleaved frames of one packet at counter `now`. Dropped (counted) when no
 * live voice holds the buffer or it has no room.
 */
void live_put(struct live_in *in, const int16_t *pcm, unsigned n, uint32_t now);

/* Audio thread. start: take a jitter buffer of LIVE_JB frames (a free voice's last
 * LIVE_JB_BLKS cache blocks); hz = the stamps' counter rate. stop: hand the buffer back; the
 * voice is free once live_idle().
 */
void live_start(struct live *l, int16_t *jb, float hz);
void live_stop(struct live *l);
bool live_idle(const struct live *l);
/* Once a block, before live_render: what came in, the host-stop check, the PI loop. */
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
