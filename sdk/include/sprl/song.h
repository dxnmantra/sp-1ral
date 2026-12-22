/*
 * sp-1ral SDK: sp-1ll song region, catalog and song header (CONTRACTS §12). Pure C, no
 * Zephyr calls: the installer, the host tests and the sp-1ll engine share it. Python mirror:
 * tools/sprl_song.py (same offsets, round-trip tested).
 *
 *   area      = capacity - 64 MiB (library) - 16 MiB (mod area)           (CONTRACTS §4, §9)
 *   [0, 8192)                 old stock album start: never read, never written
 *   [8192, 8256) [8256, 8320) catalog copies A and B (header block + 32 entry blocks used)
 *   [8320, 16384)             reserved (catalog growth): nobody writes it
 *   [16384, area - 8192)      song data (songs, set record, jam pool)
 *   [area - 8192, area)       guard below the mod area: nobody writes it
 *
 * All little-endian, 512-byte blocks. Song uid = the song header's crc32 (of bytes 0-507, stored
 * at 508; before sp-1ll 0.18.0 the crc32 of the whole block, the same for every song).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_SONG_H_
#define SPRL_SONG_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sprl/abi.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- region (blocks) ---- */
#define SPRL_SONG_CAT          8192u  /* catalog copy A; B at + SPRL_SONG_CAT_COPY */
#define SPRL_SONG_CAT_COPY     64u    /* blocks per copy slot */
#define SPRL_SONG_CAT_USED     33u    /* header + 32 entry blocks */
#define SPRL_SONG_DATA         16384u /* first song data block */
#define SPRL_SONG_GUARD        8192u  /* blocks left free below the mod area */
#define SPRL_SONG_LIB_BLOCKS   (64u * 1024u * 1024u / 512u)  /* CONTRACTS §4 */
#define SPRL_SONG_MIN_CAP      (128u * 1024u * 1024u / 512u) /* card <= 128 MiB: no region */
#define SPRL_SONG_ALIGN        16u    /* host allocation: song starts 16-block aligned */

/* End of the song data range (exclusive) on a card of `cap` blocks: area - 8192. 0 = no
 * region (card <= 128 MiB, or too small to hold any data).
 */
static inline uint32_t sprl_song_data_end(uint32_t cap)
{
	if (cap <= SPRL_SONG_MIN_CAP) {
		return 0;
	}
	uint32_t area = cap - SPRL_SONG_LIB_BLOCKS - SPRL_MOD_AREA_BLOCKS;

	return area > SPRL_SONG_DATA + SPRL_SONG_GUARD ? area - SPRL_SONG_GUARD : 0;
}

/* n >= 1 blocks at lba, all inside [lo, hi), no 32-bit wrap */
static inline bool sprl_song_inside(uint32_t lo, uint32_t hi, uint32_t lba, uint32_t n)
{
	return n != 0 && lba >= lo && lba < hi && n <= hi - lba;
}

/* ---- catalog (§12.1) ---- */
#define SPRL_CAT_MAGIC   "SP1LCAT1"
#define SPRL_CAT_VERSION 1u
#define SPRL_CAT_MAX     256u
#define SPRL_CAT_ENTRY   64u

struct sprl_cat_hdr { /* block 0 of a copy; the rest of the block is 0 */
	char magic[8];
	uint32_t seq;        /* wrapping; the newer valid copy wins */
	uint16_t count;      /* entries, <= 256 */
	uint16_t version;    /* 1 */
	uint32_t data_start; /* SPRL_SONG_DATA */
	uint32_t data_end;   /* sprl_song_data_end(cap) */
	uint32_t entries_crc; /* crc32 of the count x 64 entry bytes (blocks 1..) */
	uint32_t hdr_crc;    /* crc32 of bytes [0, 28) */
} __packed;
BUILD_ASSERT(sizeof(struct sprl_cat_hdr) == 32, "CONTRACTS §12.1");

/* catalog entry flags */
#define SPRL_CAT_F_BEATMAP  0x01u
#define SPRL_CAT_F_SLICE    0x02u
#define SPRL_CAT_F_HIDDEN   0x04u
#define SPRL_CAT_F_JAM      0x08u /* the jam pool */
#define SPRL_CAT_F_SET      0x10u /* the set record */
#define SPRL_CAT_F_NOGRID   0x20u
#define SPRL_CAT_F_STRETCH  0x40u

struct sprl_cat_entry {
	uint32_t start;    /* absolute block */
	uint32_t len;      /* blocks */
	uint32_t uid;      /* the song header's crc32 (bytes 0-507, stored at 508) */
	uint32_t bpm;      /* Q16.16 */
	uint8_t key;       /* tonic 0-11, bit 7 = minor */
	uint8_t flags;     /* SPRL_CAT_F_* */
	uint16_t duration; /* seconds */
	char title[28];    /* UTF-8, NUL-padded */
	char artist[16];
} __packed;
BUILD_ASSERT(sizeof(struct sprl_cat_entry) == SPRL_CAT_ENTRY, "CONTRACTS §12.1");

/* Header check without the entries (the caller passes crc32 of bytes [0, 28)): magic,
 * version, count, bounds = this card's, header crc.
 */
static inline bool sprl_cat_hdr_ok(const struct sprl_cat_hdr *h, uint32_t hdr_crc,
				   uint32_t data_end)
{
	return data_end != 0 && __builtin_memcmp(h->magic, SPRL_CAT_MAGIC, 8) == 0 &&
	       h->version == SPRL_CAT_VERSION && h->count <= SPRL_CAT_MAX &&
	       h->data_start == SPRL_SONG_DATA && h->data_end == data_end &&
	       h->hdr_crc == hdr_crc;
}

/* An entry the device may read: its extent lies inside the song data range. */
static inline bool sprl_cat_entry_ok(const struct sprl_cat_entry *e, uint32_t data_end)
{
	return sprl_song_inside(SPRL_SONG_DATA, data_end, e->start, e->len);
}

/* seq a newer than b (32-bit wrapping) */
static inline bool sprl_cat_newer(uint32_t a, uint32_t b)
{
	return (int32_t)(a - b) > 0;
}

/* ---- song header (§12.2), block 0 of a song ---- */
#define SPRL_SONG_MAGIC   "SP1LSNG1"
#define SPRL_SONG_VERSION 1u
#define SPRL_SONG_VERSION_STEMS 2u /* stems at their own rates (byte 198, sp-1ll 0.19.0) */
#define SPRL_SONG_CODEC_IMA4 0u /* IMA-ADPCM 4-bit stereo, 505 frames per block */
#define SPRL_SONG_RATE    48000u
/* lo-fi: stems stored at 48 kHz / 2 or / 4 (positions and frames stay in 48 kHz frames) */
#define SPRL_SONG_RATE_OK(r) ((r) == SPRL_SONG_RATE || (r) == SPRL_SONG_RATE / 2 || (r) == SPRL_SONG_RATE / 4)
#define SPRL_SONG_FRAMES_PER_BLOCK 505u

/* tempo / key flags (header byte 31) */
#define SPRL_SONG_T_GRID    0x01u
#define SPRL_SONG_T_MANUAL  0x02u
#define SPRL_SONG_T_BPMHAND 0x04u
#define SPRL_SONG_T_KEYHAND 0x08u
#define SPRL_SONG_T_STRETCH 0x10u
/* bits 5-7: the ratio of the set tempo a pre-stretched song was counted at (the studio's; not read here) */

/* stem roles */
enum { SPRL_ROLE_DRUMS, SPRL_ROLE_BASS, SPRL_ROLE_OTHER, SPRL_ROLE_VOCALS };
#define SPRL_SONG_ROLL_DEFAULT 0xE4u /* positions 0..3 = drums, bass, other, vocals */

struct sprl_song_stem {
	uint32_t start; /* blocks from the song start; 0 with len 0 = no stem */
	uint32_t len;   /* blocks */
	uint8_t role;
	int8_t trim;    /* gain trim, 0.25 dB steps */
	char name[6];
} __packed;

struct sprl_song_chord {
	uint8_t type;       /* 0 pad, 1 pluck, 2 slice, 3 harmonizer, 4 arpeggio, 5/6 sample */
	uint8_t params[15];
	uint32_t slice_start; /* blocks from the song start */
	uint32_t slice_len;   /* bytes */
	uint8_t root;
	int8_t cents;
	uint8_t loop_start[3]; /* u24 LE, samples */
	uint8_t loop_end[3];
} __packed;

struct sprl_song_hdr {
	char magic[8];
	uint16_t version;
	uint16_t codec;
	uint32_t rate;
	uint32_t frames;
	uint32_t bpm;       /* Q16.16 (pre-stretched: the stretch tempo) */
	uint32_t downbeat;  /* frame */
	uint8_t beats_per_bar;
	uint8_t key;        /* tonic 0-11, bit 7 = minor */
	uint8_t key_conf;   /* 255 = set by hand */
	uint8_t tflags;     /* SPRL_SONG_T_* */
	uint32_t cue[4];    /* cue bars, 0 = bar 1 */
	struct sprl_song_stem stem[4];
	uint32_t beatmap_start; /* blocks from the song start */
	uint32_t beatmap_count; /* anchors: u32 source frame per bar */
	struct sprl_song_chord chord;
	char title[28];
	char artist[16];
	uint8_t roll;       /* 2 bits per roll position: the role id */
	uint8_t pad0[3];
	uint8_t chain[4][48];
	uint8_t macro[4][25];
	uint32_t notes_start;
	uint16_t notes_len;
	uint8_t notes_bits;
	uint8_t pad1;
	uint32_t orig_bpm;  /* Q16.16, pre-stretched only */
	uint8_t hiss;       /* lo-fi tape bed level under the "other" stem, 0 = none */
	uint8_t pad2[3];
	uint32_t crc;       /* crc32 of bytes [0, 508) */
} __packed;
/* chord params (sprl_song_chord.params, CONTRACTS §12.2; 0 = the default) */
enum { SPRL_CHORD_TONE, SPRL_CHORD_ATTACK, SPRL_CHORD_RELEASE, SPRL_CHORD_DETUNE, SPRL_CHORD_LEVEL,
       SPRL_CHORD_CENTER, SPRL_CHORD_SPACING, SPRL_CHORD_RATE, SPRL_CHORD_PATTERN,
       SPRL_CHORD_VUP, SPRL_CHORD_VDN, SPRL_CHORD_SOURCE, SPRL_CHORD_HOLD, SPRL_CHORD_BEND,
       SPRL_CHORD_NOTES };

/* note track (CONTRACTS §12.2): the extent at notes_start; block 0 is this header, each stem's
 * track starts on a block, one byte per segment: bits 0-3 pitch class (15 = no note), bits 4-6
 * confidence 0-7, bit 7 = 0.
 */
#define SPRL_NOTES_MAGIC "SP1LNTK1"
#define SPRL_NOTES_NONE  15u
#define SPRL_NOTES_SEG50 0x10u /* notes_bits: 50 ms segments (no grid), else 1/16 beat */
struct sprl_notes_hdr {
	char magic[8];
	uint32_t segs;     /* segments per stem track */
	int8_t cents;      /* tuning against A440 */
	uint8_t pad0[3];
	struct {
		uint16_t start; /* blocks from the extent start, 0 = not analyzed */
		uint16_t len;   /* blocks */
	} stem[4];
	uint32_t crc;      /* crc32 of the extent's blocks 1 .. notes_len - 1 */
	uint8_t pad1[476];
} __packed;

BUILD_ASSERT(sizeof(struct sprl_notes_hdr) == 512, "CONTRACTS §12.2");
BUILD_ASSERT(sizeof(struct sprl_song_stem) == 16, "CONTRACTS §12.2");
BUILD_ASSERT(sizeof(struct sprl_song_chord) == 32, "CONTRACTS §12.2");
BUILD_ASSERT(sizeof(struct sprl_song_hdr) == 512, "CONTRACTS §12.2");
BUILD_ASSERT(offsetof(struct sprl_song_hdr, stem) == 48 &&
	     offsetof(struct sprl_song_hdr, chord) == 120 &&
	     offsetof(struct sprl_song_hdr, title) == 152 &&
	     offsetof(struct sprl_song_hdr, roll) == 196 &&
	     offsetof(struct sprl_song_hdr, chain) == 200 &&
	     offsetof(struct sprl_song_hdr, macro) == 392 &&
	     offsetof(struct sprl_song_hdr, notes_start) == 492 &&
	     offsetof(struct sprl_song_hdr, orig_bpm) == 500 &&
	     offsetof(struct sprl_song_hdr, crc) == 508, "CONTRACTS §12.2 offsets");

/* Header check (the caller passes crc32 of bytes [0, 508)): magic, version, codec, rate,
 * and every stem extent inside the song's `blocks` (the catalog entry's length).
 */
static inline bool sprl_song_hdr_ok(const struct sprl_song_hdr *h, uint32_t crc, uint32_t blocks)
{
	if (__builtin_memcmp(h->magic, SPRL_SONG_MAGIC, 8) != 0 || (h->version != SPRL_SONG_VERSION && h->version != SPRL_SONG_VERSION_STEMS) ||
	    h->codec != SPRL_SONG_CODEC_IMA4 || !SPRL_SONG_RATE_OK(h->rate) || h->crc != crc) {
		return false;
	}
	for (int i = 0; i < 4; i++) {
		const struct sprl_song_stem *s = &h->stem[i];

		if (s->len && !sprl_song_inside(1, blocks, s->start, s->len)) {
			return false;
		}
	}
	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* SPRL_SONG_H_ */
