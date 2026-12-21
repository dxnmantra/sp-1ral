/*
 * sp-1ll hardware tuning record: every value that depends on testing a real SP-1, in one
 * record kept in the SDK app store (sprl/store.h). Each field has a compiled default, a range
 * and units. The installer writes the record (the studio's "device tuning" section,
 * tools/sprl_tune.py); sp-1ll reads it at boot and only ever writes it back byte for byte,
 * with its device draws after it.
 *
 * Record bytes, little-endian: u16 version (SP1LL_TUNE_VERSION), u16 count, count x u16
 * fields in the order below, u32 crc32 (zlib) of everything before it. Fields are only ever
 * appended: a shorter record takes the defaults for the rest, a longer one's extra fields are
 * ignored. The store record is this record, then the app's device draws (ENG_DRAWS bytes,
 * written by sp-1ll itself; a record of 0 fields when there is no tuning record). Writing the
 * tuning record alone clears the draws.
 *
 * Load: a bad record (version, count, length, crc) or one that fails the sanity rules
 * (ladders, LED map) is dropped whole: the compiled defaults run and the LEDs nack at boot.
 * A field outside its range is clamped to it (also nacked at boot). No record (deleted, or
 * never written): the defaults, no nack.
 *
 * Kit-level values are not here and cannot be tuned: the Track1+4 exit (the kit decodes it
 * from the board's adc-keys levels), the dead-man (Function, a GPIO, CONFIG_SPRL_DEADMAN_MS),
 * the restart hold time and the watchdog. So no record can make the way out unreachable.
 *
 * Not hardware-tuned, so not here: the master volume law (16 steps, gain = v^2).
 *
 * Plain portable C (host-tested; the Python mirror is tools/sprl_tune.py).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SP1LL_TUNE_H_
#define SP1LL_TUNE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SP1LL_TUNE_VERSION 1

/* X(id, name, default, min, max, units). The ladder defaults are board sp1's adc-keys
 * levels; the app takes them from its devicetree at build time.
 */
#define SP1LL_TUNE_FIELDS(X)                                                              \
	/* Track ladder (AIN0): the level of each Track combination, mask 1-15 (bit 0 =     \
	 * Track 1), then Play's four levels. Nearest level wins; all up = 0 mV.            \
	 */                                                                                \
	X(TRACK_1, "track_mv_1", 190, 40, 340, "mV")                                       \
	X(TRACK_2, "track_mv_2", 357, 207, 507, "mV")                                      \
	X(TRACK_3, "track_mv_3", 506, 356, 656, "mV")                                      \
	X(TRACK_4, "track_mv_4", 645, 495, 795, "mV")                                      \
	X(TRACK_5, "track_mv_5", 766, 616, 916, "mV")                                      \
	X(TRACK_6, "track_mv_6", 876, 726, 1026, "mV")                                     \
	X(TRACK_7, "track_mv_7", 975, 825, 1125, "mV")                                     \
	X(TRACK_8, "track_mv_8", 1073, 923, 1223, "mV")                                    \
	X(TRACK_9, "track_mv_9", 1156, 1006, 1306, "mV")                                   \
	X(TRACK_10, "track_mv_10", 1235, 1085, 1385, "mV")                                 \
	X(TRACK_11, "track_mv_11", 1309, 1159, 1459, "mV")                                 \
	X(TRACK_12, "track_mv_12", 1374, 1224, 1524, "mV")                                 \
	X(TRACK_13, "track_mv_13", 1437, 1287, 1587, "mV")                                 \
	X(TRACK_14, "track_mv_14", 1495, 1345, 1645, "mV")                                 \
	X(TRACK_15, "track_mv_15", 1547, 1397, 1697, "mV")                                 \
	X(PLAY_1, "play_mv_1", 1600, 1450, 1750, "mV")                                     \
	X(PLAY_2, "play_mv_2", 1646, 1496, 1796, "mV")                                     \
	X(PLAY_3, "play_mv_3", 1687, 1537, 1837, "mV")                                     \
	X(PLAY_4, "play_mv_4", 1771, 1621, 1921, "mV")                                     \
	/* vol ladder (AIN1): two levels per key, then the vol+ & vol- pair (0 = not       \
	 * measured: never decoded, so the restart stays off).                              \
	 */                                                                                \
	X(RWD_LO, "rwd_mv_lo", 355, 155, 555, "mV")                                        \
	X(RWD_HI, "rwd_mv_hi", 441, 241, 641, "mV")                                        \
	X(VDN_LO, "vdn_mv_lo", 638, 438, 838, "mV")                                        \
	X(VDN_HI, "vdn_mv_hi", 793, 593, 993, "mV")                                        \
	X(FWD_LO, "fwd_mv_lo", 1064, 864, 1264, "mV")                                      \
	X(FWD_HI, "fwd_mv_hi", 1321, 1121, 1521, "mV")                                     \
	X(VUP_LO, "vup_mv_lo", 1598, 1398, 1798, "mV")                                     \
	X(VUP_HI, "vup_mv_hi", 1984, 1784, 2184, "mV")                                     \
	X(PAIR, "pair_mv", 0, 0, 3300, "mV, 0 = off")                                      \
	/* faders and the control scan */                                                  \
	X(FADER_FULL, "fader_full", 3701, 2000, 4095, "raw counts at the top")            \
	X(FADER_OFFSET, "fader_offset", 0, 0, 400, "raw counts at the bottom")            \
	X(DEADBAND, "deadband", 2, 1, 32, "of 1023")                                       \
	X(FLUSH_MS, "flush_ms", 50, 8, 500, "ms: a change inside the deadband is sent")   \
	X(SCAN_MS, "scan_ms", 8, 4, 20, "ms: fader and ladder scan period")               \
	X(SETTLE_MS, "settle_ms", 24, 0, 200, "ms: faders frozen after a ladder key")      \
	X(ROCKER_FADERS, "rocker_faders", 1, 0, 1, "1 = faders read under rwd / fwd")     \
	X(SAG_K, "sag_k", 1780, 0, 20000, "1e-5: rail sag gain K")                         \
	X(SAG_A, "sag_a", 3604, 2000, 4095, "raw counts: ladder divider A")               \
	X(SAG_FWD, "sag_r_fwd", 1216, 0, 3500, "raw counts: fwd load r")                   \
	X(SAG_RWD, "sag_r_rwd", 403, 0, 3500, "raw counts: rwd load r")                    \
	/* CPU: cycles per 48 kHz frame (1,333 at 64 MHz) */                               \
	X(BUDGET_PCT, "budget_pct", 85, 50, 95, "% of the CPU")                            \
	X(CY_OVERHEAD, "cy_overhead", 339, 0, 1333, "cycles/frame")                        \
	X(CY_VOICE, "cy_voice", 95, 0, 1333, "cycles/frame: a voice at 1.0x")             \
	X(CY_RESAMPLE, "cy_resample", 225, 0, 1333, "cycles/frame: a resampling voice")   \
	X(CY_XFADE, "cy_xfade", 152, 0, 1333, "cycles/frame: a crossfading voice at 1.0x") \
	X(CY_CUT, "cy_cut", 10, 0, 1333, "cycles/frame: a voice cut to silence")          \
	X(CY_FILTER, "cy_filter", 55, 0, 1333, "cycles/frame")                             \
	X(CY_SCOOP, "cy_scoop", 55, 0, 1333, "cycles/frame")                               \
	X(CY_MIDS, "cy_mids", 60, 0, 1333, "cycles/frame")                                 \
	X(CY_COLOR, "cy_color", 165, 0, 1333, "cycles/frame")                              \
	X(CY_VERB, "cy_verb", 220, 0, 1333, "cycles/frame")                            \
	X(CY_WAH, "cy_wah", 90, 0, 1333, "cycles/frame")                                   \
	X(CY_DUCK, "cy_duck", 45, 0, 1333, "cycles/frame")                                 \
	X(CY_BREP, "cy_brep", 390, 0, 1333, "cycles/frame: beat repeat")                   \
	X(CY_SEND, "cy_send", 8, 0, 1333, "cycles/frame")                                  \
	X(CY_BLEND, "cy_blend", 50, 0, 1333, "cycles/frame")                               \
	X(CY_LR2, "cy_lr2", 100, 0, 1333, "cycles/frame")                                  \
	X(CY_LR4, "cy_lr4", 120, 0, 1333, "cycles/frame")                                  \
	/* eMMC */                                                                         \
	X(EMMC_BUS, "emmc_bus", 2, 0, 2, "0 bit-bang, 1 SPIM 16 MHz, 2 SPIM 32 MHz")       \
	X(READ_SEED, "read_seed", 900, 100, 4000, "blocks/s until a rate is measured")  \
	/* timing, LEDs */                                                                 \
	X(LATE_MS, "late_ms", 30, 0, 60, "ms: snap late window")                           \
	X(GLIDE_MS, "glide_min_ms", 30, 10, 100, "ms: shortest fader glide")              \
	X(LED_1, "led_1", 0, 0, 7, "Track 1 LED output")                                   \
	X(LED_2, "led_2", 1, 0, 7, "Track 2 LED output")                                   \
	X(LED_3, "led_3", 2, 0, 7, "Track 3 LED output")                                   \
	X(LED_4, "led_4", 3, 0, 7, "Track 4 LED output")                                   \
	X(LED_5, "led_5", 4, 0, 7, "Play 1 (top) LED output")                              \
	X(LED_6, "led_6", 5, 0, 7, "Play 2 LED output")                                    \
	X(LED_7, "led_7", 6, 0, 7, "Play 3 LED output")                                    \
	X(LED_8, "led_8", 7, 0, 7, "Play 4 (bottom) LED output")                                     \
	X(CY_SHIFT, "cy_shift", 245, 0, 1333, "cycles/frame: whammy, one interval")                  \
	X(CY_SHIFT2, "cy_shift2", 165, 0, 1333, "cycles/frame: whammy, a 2nd interval")              \
	X(CY_GRAIN, "cy_grain", 270, 0, 1333, "cycles/frame: granular, 8 grains + its loop")                    \
	X(CY_WARP, "cy_warp", 10, 0, 1333, "unused since 0.17.0 (was granular warp)")                   \
	X(CY_GSRC, "cy_gsrc", 3, 0, 1333, "cycles/frame: granular from another source")              \
	X(GRAIN_MONO, "grain_mono", 0, 0, 1, "unused since 0.17.0 (the window is 1 s mono)")     \
	X(CY_PAD, "cy_pad", 320, 0, 1333, "cycles/frame: chord pad, 4 tones")                       \
	X(CY_PLUCK, "cy_pluck", 155, 0, 1333, "cycles/frame: chord pluck, 4 strings")               \
	X(CY_HARM, "cy_harm", 300, 0, 1333, "cycles/frame: chord stem harmonizer, 3 copies")        \
	X(CY_SARP, "cy_sarp", 78, 0, 1333, "cycles/frame: chord stem arpeggio")                     \
	X(RD_REQ_US, "rd_req_us", 130, 0, 2500, "us: eMMC read CPU per request")                    \
	X(RD_BLK_US, "rd_blk_us", 120, 0, 2500, "us: eMMC read CPU per block")            \
	X(MAC_PICKUP, "mac_pickup", 20, 2, 200, "of 1023: a Function macro waits for this move")  \
	/* the brake (Function + rwd): its sound on the master bus, each style's cost; 0.16.2 */  \
	X(CY_BTAPE, "cy_brake_tape", 60, 0, 1333, "cycles/frame: brake, tape (the bus resampler)") \
	X(CY_BCRUSH, "cy_brake_crush", 50, 0, 1333, "cycles/frame: brake, crush")                 \
	X(CY_BWASH, "cy_brake_wash", 130, 0, 1333, "cycles/frame: brake, wash")                    \
	X(BRAKE_STYLE, "brake_style", 0, 0, 15, "0 tape, 1 crush, 2 wash (others: tape)")          \
	/* 0.16.3: a lo-fi mix at 24 kHz */                                             \
	X(CY_UP, "cy_up", 16, 0, 1333, "cycles/frame: 24 -> 48 kHz upsampler (lo-fi mix)")        \
	X(CY_VDEC, "cy_vdec", 16, 0, 1333, "cycles/frame: a lo-fi voice's decode (not halved at 24 kHz)") \
	X(LOFI_24K, "lofi_24k", 1, 0, 1, "1 = a lo-fi mix runs at 24 kHz (0: always 48 kHz)")  \
	/* 0.18.0: USB-MIDI clock in */                                                          \
	X(CY_MIDI, "cy_midi", 12, 0, 1333, "cycles/frame: a USB-MIDI clock while it holds the tempo") \
	/* the lo-fi tape bed on the master, linear: twice the value = + 6 dB */                     \
	X(BED_LVL, "bed_lvl", 2866, 0, 5732, "tape bed level on a lo-fi song: 0 off, 2866 = about -46 dBFS rms, 5732 = -40")

#define SP1LL_TUNE_ID(id, name, def, lo, hi, units) SP1LL_T_##id,
enum sp1ll_tune_id { SP1LL_TUNE_FIELDS(SP1LL_TUNE_ID) SP1LL_TUNE_N };
#undef SP1LL_TUNE_ID

#define SP1LL_TUNE_BYTES (4 + 2 * SP1LL_TUNE_N + 4)

struct sp1ll_tune {
	uint16_t v[SP1LL_TUNE_N];
};

struct sp1ll_tune_field {
	const char *name, *units;
	uint16_t def, min, max;
};
extern const struct sp1ll_tune_field sp1ll_tune_fields[SP1LL_TUNE_N];

enum { SP1LL_TUNE_OK, SP1LL_TUNE_CLAMPED, SP1LL_TUNE_BAD, SP1LL_TUNE_NONE };

void sp1ll_tune_default(struct sp1ll_tune *t);
/* SP1LL_TUNE_BYTES into buf; returns that length. */
size_t sp1ll_tune_pack(const struct sp1ll_tune *t, uint8_t *buf);
/* t holds the defaults to use (the app's); len 0 or a record of 0 fields = no record
 * (SP1LL_TUNE_NONE). OK or CLAMPED: t holds the record. BAD: t is unchanged. Bytes after the
 * record are the app's (its device draws) and ignored here.
 */
int sp1ll_tune_load(struct sp1ll_tune *t, const uint8_t *buf, size_t len);
/* The store record's tuning part: its length if it is one (version, count, crc; the values
 * unchecked), else 0. sp1ll_tune_empty(): the 8-byte record of 0 fields; returns 8.
 */
size_t sp1ll_tune_part(const uint8_t *buf, size_t len);
size_t sp1ll_tune_empty(uint8_t *buf);
/* The sanity rules (every field in range assumed):
 * - Track ladder: masks 1-15 rising by >= 20 mV, then Play's 4 levels rising, the first at
 *   least 1 mV above all four Tracks;
 * - vol ladder: each key's lo <= hi, the keys in the order rwd, vol-, fwd, vol+ with >= 20
 *   mV between one key's hi and the next one's lo;
 * - the pair: 0, or >= 80 mV from every single-key level and from all up (0 mV);
 * - the rocker loads r below the divider A (the sag model divides by A - r);
 * - the LED map: a permutation of 0-7.
 * So every key and combination the board knows keeps a level of its own: none can shadow
 * another.
 */
bool sp1ll_tune_sane(const struct sp1ll_tune *t);
/* The engine's share: the cost table, the budget, the late window, the glide minimum and the
 * read rate seed. The rest is the app's (ladders, faders, scan, eMMC bus, LED map).
 */
struct eng_cfg;
void sp1ll_tune_cfg(const struct sp1ll_tune *t, struct eng_cfg *c);

/* The ladders, decoded like Zephyr's adc-keys: the nearest level wins (all up = 0 mV; a tie
 * goes to the earlier level), and a key changes once two samples in a row agree. Masks are
 * enum eng_key bits.
 */
#define SP1LL_LADDER_MAX 20
struct sp1ll_ladder {
	uint16_t mv[SP1LL_LADDER_MAX], mask[SP1LL_LADDER_MAX];
	uint8_t n;
	uint16_t state, last; /* reported keys, the previous sample's */
};
void sp1ll_ladder_track(struct sp1ll_ladder *l, const struct sp1ll_tune *t);
void sp1ll_ladder_vol(struct sp1ll_ladder *l, const struct sp1ll_tune *t);
uint16_t sp1ll_ladder_decode(const struct sp1ll_ladder *l, int mv);
/* One sample: returns the keys that changed (now in l->state). */
uint16_t sp1ll_ladder_step(struct sp1ll_ladder *l, int mv);

#endif /* SP1LL_TUNE_H_ */
