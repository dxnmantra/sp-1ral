/* wakes-sp1 — faders and button ladders. See sp1_controls.h. */
/* From Worldwave/Wakes @ 4956b79 (MIT, Copyright (c) 2026 Adara Barami | Worldwave).
 * sp-1ral changes marked "sp-1ral:". SPDX-License-Identifier: MIT */
#include "sp1_controls.h"

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/input/input.h>
#include <zephyr/sys/atomic.h>
#include <stdio.h>

#include "sp1_board.h"

/* sp-1ral: channels by name from board sp1's zephyr,user (upstream: indices into its own
 * io-channels list). The ladders keep the board's settings (gain 1/4, VDD/4), which the
 * board's adc-keys drivers use; only the faders get upstream's (app.overlay). */
#define SPEC(name) ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), name)

static const struct adc_dt_spec lad_spec[2] = { SPEC(tracks), SPEC(volume) };
static const struct adc_dt_spec fad_spec[SP1_NUM_FADERS] = {
	SPEC(fader1), SPEC(fader2), SPEC(fader3), SPEC(fader4)
};

static bool ok;

static uint16_t lad_raw[2];
static uint16_t fad_raw[SP1_NUM_FADERS];      /* last VALID fader sample */
static void track_touch(void);                 /* shutdown suppression: below the scan */
static uint16_t fad_scratch[SP1_NUM_FADERS];  /* this scan, maybe sagged */
static bool     fad_valid;
static enum sp1_rail rail;
static uint32_t scan_errors;   /* dropped scans; see sp1_controls_scan() */

/* sp-1ral: upstream's threshold tables (31 ladder-0 states, 4 ladder-1 states, measured at
 * gain 1/6 + internal reference, matched within +-40 counts) are removed with
 * ladder_decode(): the board's adc-keys drivers own both ladders and the safety kit's
 * Track1+Track4 exit reads them, so the keys arrive as input events (on_key() below). The
 * ladders are still read raw, at the board's settings, for the rail state (idle reads 0 at
 * any gain). */
#define THRESHOLDS_MEASURED 1

/* Bit per button within a ladder-0 reading. */
#define M_T1   0x01u
#define M_T2   0x02u
#define M_T3   0x04u
#define M_T4   0x08u
#define M_PLAY 0x10u


/* Ladder 1 is single-press only -- there is no combination to decode, which the
 * measured values bear out: four states 329 to 602 counts apart. The mask here is
 * just an index tag, not a bitfield to be combined. */
#define M_VOL_UP   0x01u
#define M_VOL_DOWN 0x02u
#define M_FFWD     0x04u
#define M_RWD      0x08u

/* sp-1ral: keys held, from adc-keys input events, as the masks above (ladder 0: Track 1-4,
 * Play; ladder 1: VOL+/-, FFWD, RWD). */
static atomic_t evt_mask0, evt_mask1;

static void on_key(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	if (evt->type != INPUT_EV_KEY) {
		return;
	}
	atomic_t *m;
	atomic_val_t bit;
	switch (evt->code) {
	case INPUT_KEY_1:           m = &evt_mask0; bit = M_T1;       break;
	case INPUT_KEY_2:           m = &evt_mask0; bit = M_T2;       break;
	case INPUT_KEY_3:           m = &evt_mask0; bit = M_T3;       break;
	case INPUT_KEY_4:           m = &evt_mask0; bit = M_T4;       break;
	case INPUT_KEY_PLAY:        m = &evt_mask0; bit = M_PLAY;     break;
	case INPUT_KEY_VOLUMEUP:    m = &evt_mask1; bit = M_VOL_UP;   break;
	case INPUT_KEY_VOLUMEDOWN:  m = &evt_mask1; bit = M_VOL_DOWN; break;
	case INPUT_KEY_FASTFORWARD: m = &evt_mask1; bit = M_FFWD;     break;
	case INPUT_KEY_BACK:        m = &evt_mask1; bit = M_RWD;      break;
	default: return;
	}
	if (evt->value) {
		(void)atomic_or(m, bit);
	} else {
		(void)atomic_and(m, ~bit);
	}
}
INPUT_CALLBACK_DEFINE(NULL, on_key, NULL);

/* sp-1ral: Play sits 3-8 mV above all four Track keys held (board sp1.dts), and adc-keys may
 * report either for a Play press, so all four Tracks count as Play (as apps/sp66). Upstream's
 * table had both states 58 counts apart and ignored the four-key chord. */
static uint8_t keys_mask0(void)
{
	const uint8_t m = (uint8_t)atomic_get(&evt_mask0);
	return (m & (M_T1 | M_T2 | M_T3 | M_T4)) == (M_T1 | M_T2 | M_T3 | M_T4) ? M_PLAY : m;
}

/* A press must decode identically on two consecutive scans (~18 ms) before it is
 * reported. Cheap insurance against the one transitional sample you get while a
 * contact is closing, and short enough to stay imperceptible on a musical control.
 * sp1-tape-looper's author reached the same conclusion by a different route. */
#define DEBOUNCE_SCANS 2u

static bool held[SP1_BTN_COUNT];
static bool went_down[SP1_BTN_COUNT];
static bool went_up[SP1_BTN_COUNT];

/* Last decoded ladder-0 state, chords included. Exposed for diagnostics and for a
 * later UI that might want chords; the button API deliberately never sees them. */
static uint8_t chord_mask;

static void decode_buttons(void);

static bool exactly_one_bit(uint8_t m)
{
	return m != 0u && (m & (uint8_t)(m - 1u)) == 0u;
}

/* A single-channel blocking read. Kept per-channel rather than one multi-channel
 * sequence for two reasons: the ladder/fader/ladder ordering below has to be exact,
 * and nrfx cannot oversample a multi-channel sequence.
 *
 * 2x oversampling, chosen NOW rather than later on purpose. sp1-tape-looper's author
 * found that "audio/USB activity couples noise into the shared BTN_COM rail, so a
 * single 12-bit sample can land a band boundary off", and settled on 2x plus a sticky
 * debounce. Since the thresholds have not been measured yet, this is the moment to
 * fix the sampling -- they will be measured WITH it, and must not change afterwards.
 *
 * Do not raise it further: the same author found 4x across 6 channels stole enough
 * CPU to break their eMMC streamer. 2x is the settled figure on this board. */
static bool read_one(const struct adc_dt_spec *spec, uint16_t *out)
{
	int16_t buf = 0;
	struct adc_sequence seq = { .buffer = &buf, .buffer_size = sizeof(buf) };

	if (adc_sequence_init_dt(spec, &seq) < 0) {
		return false;
	}
	seq.oversampling = 1;      /* 2^1 = 2 conversions averaged */
	if (adc_read(spec->dev, &seq) < 0) {
		return false;
	}
	*out = (buf < 0) ? 0u : (uint16_t)buf;
	return true;
}

void sp1_controls_rail_on(void)
{
	/* ⚠️ THE RAIL MUST BE POWERED OR EVERY CONTROL READS ZERO.
	 *
	 * P1.10 (BTN_COM) supplies BOTH resistor ladders AND the four faders. Until
	 * it is driven high all six of those channels read ~0. Omitting this was the
	 * whole M1d-a failure: the capture came back as zeros, no fader moved the
	 * display, and button presses coupled tiny blips into the unpowered fader pins
	 * that tripped the movement detector and made the LEDs flicker. One missing
	 * line, three symptoms that looked like three separate bugs.
	 *
	 * sp1-midi models this as a fixed regulator that boots on; we drive it
	 * explicitly, because sp1_power_off() drives it back low on the way to
	 * SYSTEM_OFF (a rail feeding two resistor ladders is a standing current drain
	 * through sleep). So this is idempotent and called from two places: once at
	 * init, and again on every entry to ON, so the control loop never depends on
	 * what the last state transition happened to leave behind.
	 *
	 * OUTSET is written before AND after PIN_CNF on purpose: before, so the pin is
	 * never briefly driven low as it becomes an output; after, because that is the
	 * write that actually matters. */
	/* sp-1ral: nothing to do: board sp1 drives P1.10 (btn_com_reg, regulator-always-on) from
	 * boot, and sprl_poweroff() leaves it on (sdk/lib/sprl/safety.c); the app never writes
	 * the pin. */
}

int sp1_controls_init(void)
{
	sp1_controls_rail_on();

	/* Let the rail and the divider networks settle before anything is believed. */
	k_msleep(2);

	/* sp-1ral: the ladders keep the board's channel setup (adc-keys made it at boot); only
	 * the faders are set up here. adc_channel_setup() fails (busy) while adc-keys converts,
	 * so sp1_controls_scan() retries until this succeeds. */
	for (int i = 0; i < 2; i++) {
		if (!adc_is_ready_dt(&lad_spec[i])) {
			return -1;
		}
	}
	for (int i = 0; i < SP1_NUM_FADERS; i++) {
		if (!adc_is_ready_dt(&fad_spec[i]) ||
		    adc_channel_setup_dt(&fad_spec[i]) < 0) {
			return -1;
		}
	}
	ok = true;
	return 0;
}

/* Rail load from the two instantaneous ladder reads.
 *
 * ---- MEASURED 2026-09-19, capture sp1-20260919-180243.log ----
 * Idle is an exact 0 on both ladders, with no scatter at all across 1124 idle
 * samples. The lowest real press measured 209 (ladder 0) and 400 (ladder 1), and
 * nothing on either ladder ever exceeded 1817 of 4095 -- the divider simply cannot
 * reach the top of the range.
 *
 * So the earlier "or near the TOP extreme" half of this test was dead code written
 * against a guess about which way the ladder idles. Removed: a condition that can
 * never be true is worse than no condition, because the next reader assumes it
 * guards something.
 *
 * SP1_RAIL_IDLE_MAX sits between the measured idle (0) and the measured lowest
 * press (209) with about 90 counts of margin on each side. Erring high would freeze
 * the faders on noise; erring low would let a real press through as a valid fader
 * sample. 120 is the midpoint and both margins are ~15x the observed idle noise. */
#define SP1_RAIL_IDLE_MAX 120u

/* ---- sag compensation for FFWD / RWD (M3d) ---- see sp1_controls_scan(). */
#define SP1_LADDER_A      3604.0f   /* ladder model full scale (refit, 13 combos) */
#define SP1_SAG_K         0.0178f   /* rail droop per unit load X (PLAY, measured) */
#define SP1_SAG_STABLE    8u        /* before/after ladder-1 agreement, counts     */
/* sp-1ral: SP1_SAG_WINDOW (40) removed with near(): FFWD/RWD come from adc-keys. */

/* ---- audio-load sag compensation (M4a) -- ADARA'S KNOB, 0 until measured ----
 * The speaker trim went from -9 dB to -6 dB in M4a, so the class-D stage now draws up
 * to twice the peak current. Everything above handles sag caused by a BUTTON, which is
 * an event: it is detected and the sample is either discarded or corrected. Amplifier
 * sag is not an event -- it is continuous and proportional to how loud the thing is --
 * so no rejection can catch it. It would show up as all four faders reading slightly
 * LOW while the speaker is loud, i.e. a parameter that drifts with volume.
 *
 * Same shape as the button correction: true = loaded * (1 + K * load), where `load` is
 * sp1_controls_set_audio_load()'s 0..1 (the play-row meter's level, which main feeds in
 * every tick). At 0 this is exactly the M4 behaviour, bit for bit -- nothing changes
 * until a number is measured.
 *
 * ---- how to measure it (the run Adara asked for) ----
 * Park all four faders at mid travel, headphones OUT so the speaker is live, and hold a
 * loud sustained note (LEVEL up so the VCA stays open) with VOL at maximum. Compare the
 * `f1..f4` values in the console's raw lines against the same faders in silence. The
 * shift, divided by the reading and by the meter level, is K. If the shift is under
 * ~5 counts, leave this at 0: the correction would be noise. Do NOT guess a value --
 * the last time a sag number was inferred rather than measured it was wrong by 7x. */
#define SP1_SAG_AUDIO_K   0.0f

static bool fad_compensated;
static bool comp_logged;
static uint16_t last_idle[SP1_NUM_FADERS];
static float audio_load;                      /* 0..1, set by main from the meter */

/* Gain that undoes the amplifier's share of the rail droop. Exactly 1.0 while
 * SP1_SAG_AUDIO_K is 0, so the compiler folds it away until a value is measured. */
static float audio_gain(void)
{
	return 1.0f + SP1_SAG_AUDIO_K * audio_load;
}

/* sp-1ral: returns the ladder-1 reading to correct for, in upstream's ADC scale (gain 1/6,
 * internal reference), or 0 for "not compensable". The ladders are read at the board's
 * settings now, so FFWD/RWD come from the adc-keys events and the reading is upstream's
 * measured value for that key (FFWD 1216, RWD 403) instead of the live one. The ladder-0
 * idle and ladder-1 "same before and after" checks still use the live readings. */
static uint16_t sag_compensable(uint16_t b0, uint16_t b1, uint16_t a0, uint16_t a1)
{
	if (b0 > SP1_RAIL_IDLE_MAX || a0 > SP1_RAIL_IDLE_MAX) {
		return 0u;                                 /* ladder 0 busy: reject */
	}
	if ((b1 > a1 ? b1 - a1 : a1 - b1) > SP1_SAG_STABLE) {
		return 0u;                                 /* changing mid-scan     */
	}
	const atomic_val_t m1 = atomic_get(&evt_mask1);
	return m1 == M_FFWD ? 1216u :                       /* FFWD (measured) */
	       m1 == M_RWD  ? 403u  : 0u;                   /* RWD  (measured) */
}

bool sp1_faders_compensated(void) { return fad_compensated; }

void sp1_controls_set_audio_load(float load)
{
	audio_load = load < 0.0f ? 0.0f : (load > 1.0f ? 1.0f : load);
}

static enum sp1_rail classify_rail(uint16_t l0, uint16_t l1)
{
	return (l0 <= SP1_RAIL_IDLE_MAX && l1 <= SP1_RAIL_IDLE_MAX)
		? SP1_RAIL_IDLE : SP1_RAIL_LOADED;
}

void sp1_controls_scan(void)
{
	if (!ok && sp1_controls_init() != 0) {   /* sp-1ral: retried, see sp1_controls_init() */
		return;
	}

	uint16_t before0 = 0, before1 = 0, after0 = 0, after1 = 0;
	bool all_ok = true;

	/* 1. ladders BEFORE */
	all_ok &= read_one(&lad_spec[0], &before0);
	all_ok &= read_one(&lad_spec[1], &before1);

	/* 2. faders */
	for (int i = 0; i < SP1_NUM_FADERS; i++) {
		all_ok &= read_one(&fad_spec[i], &fad_scratch[i]);
	}

	/* 3. ladders AFTER -- catches a press that landed mid-scan, which would
	 *    otherwise sag some faders and not others. */
	all_ok &= read_one(&lad_spec[0], &after0);
	all_ok &= read_one(&lad_spec[1], &after1);

	/* ---- a FAILED read is not data ----
	 * read_one() leaves *out untouched on failure, and the ladder locals start at
	 * 0, so discarding the return value made a failed ladder read indistinguishable
	 * from idle: the button would decode as released, and classify_rail() would
	 * report IDLE and promote a possibly-sagged fader sample into fad_raw as
	 * trustworthy. A failed fader read silently reused the previous scan's value
	 * from the static scratch buffer.
	 *
	 * So: drop the whole scan and keep last tick's state. Stale-but-real beats
	 * synthesised. The debounce above means one dropped scan changes nothing. */
	if (!all_ok) {
		scan_errors++;
		if (scan_errors == 1u || scan_errors % 128u == 0u) {
			printk("CTRL warn: ADC scan failed (%u total)\n", scan_errors);
		}
		return;
	}

	lad_raw[0] = after0;
	lad_raw[1] = after1;

	const enum sp1_rail r_before = classify_rail(before0, before1);
	const enum sp1_rail r_after  = classify_rail(after0, after1);
	rail = (r_before == SP1_RAIL_IDLE && r_after == SP1_RAIL_IDLE)
		? SP1_RAIL_IDLE : SP1_RAIL_LOADED;

	fad_valid = (rail == SP1_RAIL_IDLE);
	fad_compensated = false;
	uint16_t sag_r;
	if (fad_valid) {
		const float ag = audio_gain();
		for (int i = 0; i < SP1_NUM_FADERS; i++) {
			const float v = (float)fad_scratch[i] * ag + 0.5f;
			fad_raw[i] = (uint16_t)(v > 4095.0f ? 4095.0f : v);
		}
	} else if ((sag_r = sag_compensable(before0, before1, after0, after1)) != 0u) {
		/* ---- FFWD / RWD held: correct the sag instead of discarding (M3d) ----
		 * Adara: faders must keep modulating while FFWD/RWD are held (the burst
		 * and the single TRIG are played WITH a fader). Rejection froze them.
		 *
		 * The rail droops in proportion to the ladder's load X = r / (A - r) (the
		 * same model that decodes the ladders), and the faders are ratiometric to
		 * that rail, so the fix is a gain: true = loaded * (1 + K * X). K is from
		 * the PLAY sag measurement (33 counts at mid-travel for X = 1.011, logs/
		 * sp1-20260920-193610.log). FFWD (X ~0.51) sags ~17 counts at mid-travel
		 * uncorrected, RWD (X ~0.13) ~4; the residual after correction should be a
		 * few counts, a few cents on F1.
		 *
		 * ONLY for a load that is (a) ladder 1 alone, (b) FFWD or RWD, (c) the same
		 * before and after the fader reads. A press landing mid-scan still fails
		 * (c) and is discarded exactly as before. Everything else -- T1-T4, PLAY,
		 * chords, VOL -- keeps plain rejection; K rests on one measured load and is
		 * not trusted beyond the light ones. */
		const uint32_t r = sag_r;   /* sp-1ral: was (before1 + after1) / 2 */
		const float x = (float)r / (SP1_LADDER_A - (float)r);
		const float g = (1.0f + SP1_SAG_K * x) * audio_gain();
		for (int i = 0; i < SP1_NUM_FADERS; i++) {
			float v = (float)fad_scratch[i] * g + 0.5f;
			fad_raw[i] = (uint16_t)(v > 4095.0f ? 4095.0f : v);
		}
		/* One diagnostic line per press, so the correction can be checked from a
		 * log: the last clean reading before the press vs the first corrected one.
		 * With the faders held still they should agree to a few counts. */
		if (!comp_logged) {
			comp_logged = true;
			printk("SAG %s x=%d.%03d: idle %u %u %u %u -> corrected %u %u %u %u\n",
			       sag_r == 1216u ? "FFWD" : "RWD",   /* sp-1ral: was near(after1, 1216) */
			       (int)x, (int)(x * 1000.0f) % 1000,
			       last_idle[0], last_idle[1],
			       last_idle[2], last_idle[3],
			       (unsigned)((float)fad_scratch[0] * g + 0.5f),
			       (unsigned)((float)fad_scratch[1] * g + 0.5f),
			       (unsigned)((float)fad_scratch[2] * g + 0.5f),
			       (unsigned)((float)fad_scratch[3] * g + 0.5f));
		}
		fad_valid = true;
		fad_compensated = true;
	}
	if (rail == SP1_RAIL_IDLE) {
		comp_logged = false;
		for (int i = 0; i < SP1_NUM_FADERS; i++) {
			last_idle[i] = fad_raw[i];
		}
	}
	if (fad_valid) {
		track_touch();      /* a rejected scan is no evidence either way */
	}

	decode_buttons();
}

/* ---- decode ----
 * Both ladders are read every scan; the tables above turn a reading into a set of
 * pressed buttons. Only a SINGLE press is dispatched: a recognised chord resolves
 * to "nothing pressed", which is the point of carrying all 31 states rather than
 * just the five singles. A chord that resolved to its nearest single would fire a
 * real UI action from a fumbled press. */
static uint8_t  prev_mask0, prev_mask1;
static uint32_t stable0, stable1;

/* Set by sp1_controls_reset_buttons(), consumed per ladder once that ladder's
 * decode has settled. One flag per ladder -- see decode_buttons() for why a single
 * shared flag was wrong twice over. */
static bool swallow0, swallow1;

void sp1_controls_reset_buttons(void)
{
	/* Called on entry to ON. A button still physically down across the
	 * transition must ADOPT that state silently -- it must not surface as a
	 * fresh press, which is what clearing held[] on its own would produce on
	 * the very next scan. So the next decode updates held[] but emits no edges. */
	for (int b = 0; b < SP1_BTN_COUNT; b++) {
		held[b] = false;
		went_down[b] = false;
		went_up[b] = false;
	}
	prev_mask0 = prev_mask1 = 0u;
	stable0 = stable1 = 0u;
	chord_mask = 0u;
	swallow0 = true;
	swallow1 = true;
}

static void decode_buttons(void)
{
	bool now[SP1_BTN_COUNT] = { false };

	/* sp-1ral: the adc-keys state instead of ladder_decode() of lad_raw[]. */
	const uint8_t m0 = keys_mask0();
	const uint8_t m1 = (uint8_t)atomic_get(&evt_mask1);

	stable0 = (m0 == prev_mask0) ? (stable0 + 1u) : 0u;
	stable1 = (m1 == prev_mask1) ? (stable1 + 1u) : 0u;
	prev_mask0 = m0;
	prev_mask1 = m1;

	/* `stable0` counts REPEATS, so the number of samples in the run is
	 * stable0 + 1. Settled means DEBOUNCE_SCANS identical decodes in a row. */
	const bool settled0 = (stable0 + 1u >= DEBOUNCE_SCANS);
	const bool settled1 = (stable1 + 1u >= DEBOUNCE_SCANS);

	/* ⚠️ chord_mask is DEBOUNCED, and that matters far more than it looks.
	 *
	 * sp1_controls_activity() returns true on chord_mask != 0, and its caller uses
	 * that to suppress the shutdown gesture -- which LATCHES for the rest of the
	 * hold. So a single stray ADC sample landing inside any of the 31 +-40 count
	 * windows would kill the 3 s power-off gesture entirely, leaving only the 6 s
	 * backstop. Above 1557 those windows are effectively continuous (the largest
	 * gap is 81 counts, so the dead zone is about half a count), which makes a
	 * mid-transition sample while PLAY is being released quite enough to do it.
	 *
	 * Taking the raw instantaneous decode here was exactly the class of mistake
	 * that stranded the device once already: an un-debounced signal used to veto
	 * power-off. */
	chord_mask = settled0 ? m0 : 0u;

	if (settled0 && exactly_one_bit(m0)) {
		switch (m0) {
		case M_T1:   now[SP1_BTN_T1] = true;   break;
		case M_T2:   now[SP1_BTN_T2] = true;   break;
		case M_T3:   now[SP1_BTN_T3] = true;   break;
		case M_T4:   now[SP1_BTN_T4] = true;   break;
		case M_PLAY: now[SP1_BTN_PLAY] = true; break;
		default: break;
		}
	}
	if (settled1 && exactly_one_bit(m1)) {
		switch (m1) {
		case M_VOL_UP:   now[SP1_BTN_VOL_UP] = true;   break;
		case M_VOL_DOWN: now[SP1_BTN_VOL_DOWN] = true; break;
		case M_FFWD:     now[SP1_BTN_FFWD] = true;     break;
		case M_RWD:      now[SP1_BTN_RWD] = true;      break;
		default: break;
		}
	}

	/* ---- edges, with BOTH directions debounced ----
	 * Presses used to require two identical decodes while releases required none:
	 * any single sample that failed the gate -- landing 40 counts off, resolving to
	 * a chord, or matching nothing -- dropped held[] and fired went_up[]. One
	 * physical press then produced release-then-press, a double trigger for any UI
	 * that acts on sp1_button_pressed(). A release is now only believed once the
	 * decode has settled, exactly like a press, so an unsettled sample changes
	 * nothing at all. */
	for (int b = 0; b < SP1_BTN_COUNT; b++) {
		/* Each ladder is judged on its own settling. A button whose ladder has
		 * not settled this scan keeps its previous held[] state and emits no
		 * edge -- that, not a fallback to "released", is what makes one bad
		 * sample a no-op. */
		const bool on_ladder1 = (b >= SP1_BTN_VOL_UP);
		const bool settled    = on_ladder1 ? settled1 : settled0;
		bool *swallow         = on_ladder1 ? &swallow1 : &swallow0;

		if (!settled) {
			went_down[b] = false;
			went_up[b] = false;
			continue;
		}
		went_down[b] = (!*swallow && now[b] && !held[b]);
		went_up[b]   = (!*swallow && !now[b] && held[b]);
		held[b]      = now[b];
	}

	/* ⚠️ THE SWALLOW IS PER-LADDER, and consumed only when THAT ladder settles.
	 *
	 * Two earlier versions of this were wrong. Clearing a single flag on the first
	 * decode was useless, because reset_buttons() zeroes stable0 and so the first
	 * decode can never report a press: the flag was spent on a guaranteed no-op and
	 * the held button surfaced as a fresh press on the next scan. Gating that single
	 * flag on "either ladder settled" failed the same way -- the quiet ladder
	 * settles immediately at idle and consumes the flag on behalf of the busy one.
	 * A held T3 then still produced a spurious went_down. Verified by simulation. */
	if (settled0) { swallow0 = false; }
	if (settled1) { swallow1 = false; }
}

uint8_t sp1_chord_mask(void)
{
	return chord_mask;
}

uint16_t sp1_fader_raw(int i)
{
	return (i >= 0 && i < SP1_NUM_FADERS) ? fad_raw[i] : 0u;
}

/* THIS scan's fader sample, sag and all. Only the sag measurement wants this --
 * everything else wants sp1_fader_raw(), which never returns a sagged reading. */
uint16_t sp1_fader_scratch(int i)
{
	return (i >= 0 && i < SP1_NUM_FADERS) ? fad_scratch[i] : 0u;
}
bool     sp1_faders_valid(void)              { return fad_valid; }
uint16_t sp1_ladder_raw(int which)           { return (which == 0 || which == 1)
							? lad_raw[which] : 0u; }
enum sp1_rail sp1_rail_state(void)           { return rail; }
bool sp1_controls_calibrated(void)           { return THRESHOLDS_MEASURED != 0; }

/* Range-checked, like the fader and ladder accessors. These take an enum, but an
 * enum is an int: a stale or computed value reads past the array otherwise, and the
 * UI layers from M3 on will index these from tables. */
static bool btn_ok(enum sp1_button b) { return (int)b >= 0 && (int)b < SP1_BTN_COUNT; }
bool sp1_button_held(enum sp1_button b)       { return btn_ok(b) && held[b]; }
bool sp1_button_pressed(enum sp1_button b)    { return btn_ok(b) && went_down[b]; }
bool sp1_button_released(enum sp1_button b)   { return btn_ok(b) && went_up[b]; }

int sp1_controls_raw_line(char *buf, size_t len)
{
	/* One line, fixed columns, easy to parse after the fact.
	 *
	 * `t` is uptime in ms. Without it a capture is a pile of numbers with no time
	 * axis: you cannot tell a slow deliberate sweep from a flick, cannot line a
	 * line up against "I pressed T2 about four seconds in", and cannot see where
	 * the logger reconnected after a gap. It costs one k_uptime_get().
	 *
	 * `rail` is here because a fader value is only meaningful when the rail is
	 * idle -- on rail=L a button is down, the shared rail is sagging, and f1..f4
	 * are low by an unknown amount. Those lines are still printed because the
	 * LADDER values on them are the whole point of the capture; it is only the
	 * fader columns that should be ignored.
	 *
	 * Note f1..f4 print fad_scratch, THIS scan's samples, sagged or not -- not the
	 * filtered fad_raw the UI uses. A capture is supposed to show what the ADC
	 * actually returned, including the sag, so the sag can be measured. */
	return snprintf(buf, len,
			"RAW t=%7u lad0=%4u lad1=%4u f1=%4u f2=%4u f3=%4u f4=%4u rail=%c",
			(uint32_t)k_uptime_get_32(),
			lad_raw[0], lad_raw[1],
			fad_scratch[0], fad_scratch[1],
			fad_scratch[2], fad_scratch[3],
			(rail == SP1_RAIL_IDLE) ? 'i' : 'L');
}

/* Fader level scaled to 0-255, for driving its own track LED.
 *
 * ⚠️ NOT `raw >> 4`. The faders top out at ~3701, not 4095 -- measured, and within
 * 4 counts across all four -- so a shift capped the LED at 231/255 and a fader
 * pushed fully up never reached full brightness. Scale against the measured top of
 * travel instead, and clamp, since a unit that reads slightly higher must not wrap.
 *
 * SP1_FADER_FULL is deliberately the measured value rather than 4095. If a future
 * unit measures differently this is the one constant to change. */
#define SP1_FADER_FULL 3701u

uint8_t sp1_fader_level(int i)
{
	const uint32_t v = (uint32_t)sp1_fader_raw(i);
	const uint32_t scaled = (v * 255u) / SP1_FADER_FULL;
	return (uint8_t)(scaled > 255u ? 255u : scaled);
}

/* ---- "was anything else touched?" ----
 *
 * This exists for one job: telling sp1_power.c that "••" is being used as a SHIFT
 * rather than as a power gesture. It deliberately does NOT need the threshold
 * tables, because it does not care WHICH control was touched, only THAT one was:
 *
 *   - any ladder button down  -> sp1_rail_state() == SP1_RAIL_LOADED
 *   - any fader moved         -> compared against a mark taken when "••" went down
 *
 * That is the whole reason it works in M1d-a, before any button decodes. */
static uint16_t mark_fad[SP1_NUM_FADERS];
static bool     marked;

/* Why sp1_controls_activity() last returned true -- for the suppression log line. */
enum { WHY_NONE = 0, WHY_BUTTON, WHY_CHORD, WHY_FADER };
static int      why_kind;
static int      why_index;
static uint16_t why_from, why_to;

/* ~2 % of full scale. Above the ADC scatter we see at rest (the faders sit at an
 * exact 0 when parked, and 2x oversampling keeps mid-travel quiet), and far below
 * any deliberate move -- a real shift gesture sweeps hundreds of counts. */
#define SP1_TOUCH_COUNTS 80u
/* ...and it must be away from the mark on this many VALID scans in a row (2 = 16 ms), the
 * buttons' own debounce. One reading 82 counts off on a fader parked at 0 suppressed a
 * shutdown on 2026-10-15 (0006.LOGS) with nobody touching it; the logged positions show no
 * sign of a worn fader (F4 is the quietest at the bottom), so a lone spike is the likely
 * cause. A real move lasts far longer than 16 ms, so shifting is unchanged. This only
 * decides whether the 3 s animation starts; the 30 s backstop never looks (rule 5a). */
#define SP1_TOUCH_SCANS  2u
static uint8_t touch_run[SP1_NUM_FADERS];   /* valid scans in a row past the threshold */

static void track_touch(void)
{
	for (int i = 0; i < SP1_NUM_FADERS; i++) {
		const uint16_t v = fad_raw[i];
		const uint16_t d = (v > mark_fad[i]) ? (uint16_t)(v - mark_fad[i])
						     : (uint16_t)(mark_fad[i] - v);
		if (!marked || d < SP1_TOUCH_COUNTS) {
			touch_run[i] = 0u;
		} else if (touch_run[i] < 255u) {
			touch_run[i]++;
		}
	}
}

void sp1_controls_activity_mark(void)
{
	for (int i = 0; i < SP1_NUM_FADERS; i++) {
		mark_fad[i] = fad_raw[i];
		touch_run[i] = 0u;
	}
	marked = true;
}

void sp1_controls_activity_clear(void)
{
	marked = false;
	for (int i = 0; i < SP1_NUM_FADERS; i++) {
		touch_run[i] = 0u;
	}
}

bool sp1_controls_activity(void)
{
	/* ---- why this no longer looks at `rail` ----
	 * It used to return true on rail == SP1_RAIL_LOADED, which means nothing more
	 * than "a ladder reads above 120 counts". That is not evidence of a press, it
	 * is evidence of a reading, and on 2026-09-19 it latched: suppression fired on
	 * every tick and the device could not be powered off at all.
	 *
	 * Now that the tables exist, ask the decoder instead. A DECODED button -- or a
	 * recognised chord -- is a real press, matched to within 40 counts of a known
	 * state and debounced over two scans. A ladder sitting at some value that
	 * matches nothing is no longer enough to veto anything.
	 *
	 * The backstop in sp1_power_tick() means a bug here can no longer strand the
	 * device either way. Both changes matter: this one makes the heuristic right,
	 * that one makes its correctness non-load-bearing. */
	for (int b = 0; b < SP1_BTN_COUNT; b++) {
		if (held[b]) {
			why_kind = WHY_BUTTON;
			why_index = b;
			return true;
		}
	}
	if (chord_mask != 0u) {
		why_kind = WHY_CHORD;  /* a recognised multi-press is still deliberate */
		return true;
	}
	if (!marked) {
		return false;
	}
	/* fad_raw is frozen while the rail is loaded, so a press cannot fake a fader
	 * move through sag -- the sagged samples were never stored. */
	for (int i = 0; i < SP1_NUM_FADERS; i++) {
		const uint16_t v = fad_raw[i];
		if (touch_run[i] >= SP1_TOUCH_SCANS) {   /* past the threshold, and stayed */
			why_kind = WHY_FADER;
			why_index = i;
			why_from = mark_fad[i];
			why_to = v;
			return true;
		}
	}
	return false;
}

/* ---- saying WHICH control, not just "a control" ----
 * The first version of the suppression line printed the ladder values and the chord
 * mask. On 2026-09-20 it printed `lad0=0 lad1=0 chord=0x00` three times -- which
 * rules OUT a button but says nothing about what it WAS, so the fader path had to be
 * inferred by elimination. This names the path and, for a fader, the move. */
int sp1_controls_activity_describe(char *buf, size_t len)
{
	static const char *const btn_name[SP1_BTN_COUNT] = {
		"PLAY", "T1", "T2", "T3", "T4", "VOL+", "VOL-", "FFWD", "RWD",
	};
	switch (why_kind) {
	case WHY_BUTTON:
		return snprintf(buf, len, "button %s held",
				(why_index >= 0 && why_index < SP1_BTN_COUNT)
				? btn_name[why_index] : "?");
	case WHY_CHORD:
		return snprintf(buf, len, "chord 0x%02X", chord_mask);
	case WHY_FADER:
		return snprintf(buf, len, "fader F%d moved %u -> %u since \"••\" went down",
				why_index + 1, why_from, why_to);
	default:
		return snprintf(buf, len, "unknown");
	}
}
