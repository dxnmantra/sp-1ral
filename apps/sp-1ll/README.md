# sp-1ll

A 4-stem song player for the SP-1. Phase 7: the set list, scenes and jams. The set record (made in
the studio's performance panel or with `tools/sprl_song.py set`) holds the set list, scenes,
lanes and settings; without one, the eMMC song catalog is the set list, in catalog order. The
first song loads. Four slots stream IMA-ADPCM stems over the SDK's SPIM3 read path, mixed by the
faders, with cuts, a beat-synced master loop and per-slot reverse / half speed. Any song in
the list can be cued and brought in stem by stem on the bar, tempo-matched to one master
beat clock. Each slot plays its stem's effect chain and has a flavor macro (Function + its
fader) that plays the effects.

Inspired by Mounir Sakho's [STEM TAPE](https://stemtape.com) and chattock's
[sp1-tape-looper](https://github.com/chattock/sp1-tape-looper): thank you both.

**Status: run on one SP-1** (0.26.1: installed to a library slot, started from the library,
songs and sets uploaded with `sprl_install.py`, chord and granular sets played; 0.99.0: installed
and started, its song skip and second sounds not yet played on a device). Also checked in
host tests, on `native_sim` and in the Renode gate. Every song read is checked to lie inside the song data region. sp-1ll writes two
places only, its write windows, set once at boot: its own app store record (the tuning record
below, only the installer writes it, and after it the device draws, written by sp-1ll only
while stopped) and the jam pool (the studio makes it; jams below).

```sh
sprl build -p always -b sp1 -d build/sp-1ll sp-1ral/apps/sp-1ll
tools/sprl_pack.py pack build/sp-1ll/zephyr/zephyr.bin -o sp-1ll.sprl --name sp-1ll --version 0.17.0 --icon 0b11000011
# sim: a song in <dir>/emmc.img, the output in <dir>/audio.wav
sprl build -p always -b native_sim/native/64 -S sp1-sim -d build/sim-sp-1ll sp-1ral/apps/sp-1ll
tools/sprl_song.py pack drums.wav bass.wav other.wav vocals.wav -o song.sp1l --bpm 120
tools/sprl_song.py pack ... -o next.sp1l --bpm 124 --cue 4 --roll vocals,other,bass,drums
tools/sprl_song.py sim-put song.sp1l next.sp1l --sim-dir <dir>   # in set-list order
build/sim-sp-1ll/zephyr/zephyr.exe --sprl-dir=<dir> --sprl-audio=wav
# jams: render one from a card image (prints its checkpoints); the studio's wasm is the same code
sh sp-1ral/apps/sp-1ll/render/build.sh <out>   # <out>/sp1ll-render, <out>/render.wasm
<out>/sp1ll-render <dir>/emmc.img <jam lba> <jam blocks> jam.wav [jam.adpcm]
# jam.adpcm: the render through the master record's encoder (= the jam's recording, byte for byte)
```

## way out

- **Track 1 + Track 4** held 1.2 s, then released, while stopped: back to the launcher menu.
  While playing it does nothing (it would cut slots 1 and 4): stop first.
- **Stop**, one of two, by the unit:
  - **Function + Play** held 1 s: stop. This is the stop while the vol pair does not decode
    (the default: `pair_mv` 0, below) and whenever a key routing is set.
  - **vol+ & vol-** held 1 s: stop, on a unit whose pair level is set (`pair_mv`) and that has
    no key routing. There Function + Play held does nothing, so a snap-back hold (controls)
    cannot stop the music by a slow Play. Held on, the pair reaches the restart at 2 s.
- **Function** alone held 3 s while stopped, then 1 s more (the LEDs sweep down; let go to
  cancel): power off.
- **vol+ & vol-** held 2 s (the music stops at 1 s, above), then released: restart the app.
  Off until the tuning record's `pair_mv` is set:
  the pair's ladder level is not measured yet (and U1's vol+ does not work), so by default
  the pair never decodes. The sim and the emulator use a stand-in level.
- With a **key routing** set for a broken vol key (below): **Track 2 + Track 3, then the
  working vol key**, all held 2 s (Function up): the same restart (countdown, release, the
  app again). It needs no measured pair level, so it works on a unit whose pair is off.
  It is not a stop: Tracks 2 and 3 cut their slots while held, so a stop on its way would be
  a second of half a mix first. With a routing the stop is Function + Play.
- **Function** held about 35 s with nothing else pressed (the app hung): the watchdog resets
  into the launcher's menu. The dead-man is 30 s here (`CONFIG_SPRL_DEADMAN_MS`), not 8 s,
  because Function is a shift. A key press under Function (Track, Play, rocker, vol; not a
  fader) restarts the 30 s, so playing with Function held does not reset; one unbroken hold
  still resets after 2 min (`CONFIG_SPRL_DEADMAN_MAX_MS`) whatever is pressed, so let go of
  Function once in a while.
- **From the host** (0.14.1+), any state, playing or recording: `tools/sprl_install.py
  to-installer` writes the console boot line (`CONFIG_SPRL_CONSOLE_BOOT`, CONTRACTS §2d) to
  the USB console (2fe3:0004). sp-1ll exits as on Track 1 + Track 4 (a jam being recorded is
  saved), and the launcher starts the installer (slot 0) directly. `sprl_install.py
  --from-app push ...` / `--from-app song push ...` do this first when no installer is up. A
  console logger can stay open meanwhile.

## device tuning

Every value that depends on a real SP-1 sits in one record, `struct sp1ll_tune`
(`engine/tune.h`), kept in the SDK app store: each has a compiled default, a range and units,
and changes without a rebuild. sp-1ll reads it once at boot.

- **ladders**: the Track ladder's 15 combination levels and Play's 4, the vol ladder's two
  levels per key, and the vol+ & vol- pair level (0 = off). Defaults: the board's adc-keys
  levels. A record whose levels are out of order, too close (20 mV), or whose pair sits
  within 80 mV of a single key is refused whole.
- **faders**: full scale and offset (raw counts), deadband, the scan period, the freeze after
  a ladder key, the rocker's sag model (K, A, r for rwd / fwd) and `rocker_faders` (the
  runtime switch; `CONFIG_SP1LL_ROCKER_FADERS` is its default).
- **cpu**: the cost table (overhead, a voice by state, each effect) and the budget percent.
- **card**: the bus (bit-bang, SPIM 16 or 32 MHz; default 32) and the read rate the admission
  starts from (900 blk/s: single-block reads on SPIM 32 MHz under a 60 % audio load, measured).
- **card cpu**: the reads' CPU, per request and per block (130 + 120 us, measured on SPIM).
- **timing, leds**: the snap late window, the shortest fader glide, the LED map.
- **macros**: `mac_pickup`, how far a fader must move (of 1023, default 20, well above the
  scan's noise) before its flavor macro wakes under Function.
- **brake**: each brake style's cost and `brake_style` (0 tape, 1 crush, 2 wash; below).

Edit it on the studio's sp-1ll page ("device tuning": read, edit within the ranges, write,
reset to defaults, JSON export / import) or with `tools/sprl_tune.py`, both through the
installer. A record that fails its crc, its version or the sanity rules runs the compiled
defaults, and all 8 LEDs double-flash at boot; a field outside its range is clamped (also a
double flash). Deleting the record (reset) restores the defaults.

Not tunable, for safety: the kit's way out. The Track1+4 exit keeps the board's compiled
levels (the kit decodes them itself, whatever the record says), the dead-man is a GPIO hold
(`CONFIG_SPRL_DEADMAN_MS`), and the restart's hold time and the watchdog are compiled in.
Not hardware-tuned, so not in the record: the master volume law (16 steps, gain = v^2).

## controls

| | stopped | playing |
|---|---|---|
| faders | slot volume (absolute) | slot volume |
| track tap (a press under 500 ms) | cut on / off | cut on / off (latched) |
| track hold | momentary cut | momentary cut; 3 tracks held: solo the 4th |
| track held + rwd / fwd | half speed / reverse (each a toggle), applied when the track is let go; the cut is left as it was (a cut slot stays cut). Reversed, a slot is a 4-bar loop: it plays backward from the place it was at through the 4 bars before it, then from that place again, in time with the stems that play forward, for as long as it is reversed. Nearer the song's start than 4 bars: the whole bars there are; under a bar in, reverse is refused (the flash). With half speed: the same bars at half the rate. Reverse off (here, by the reset, a scene or a snap-back): the slot is back where the song is, in phase, with half speed kept too; it turns when the song's blocks there are read, a few blocks late at most (under 30 ms), never with a gap | same |
| track held + vol+ / vol- | master volume, as anywhere (the vol keys only change the volume) | same |
| play | start | loop 1 beat from the press (snapped to 1/16); tap latches, hold is momentary, play again releases. A half-speed slot is not in the loop: it plays on through the song. A reversed slot keeps its own 4-bar loop |
| play triple tap | | reset on the next beat: loop off, every slot at full speed and forward, the song speed back to x 1, all on the same beat (from a baked speed a beat later if its x 1 tracks are not read yet, the rest of the reset with it); cuts, effects, macros, the wash and its devices stay. Never refused |
| play held + rocker | | move the loop back / forward by its length, with no gap: where it goes is read first, so the move comes 16 ms or more after its snap point (longer on a slow card), in time whenever it comes |
| vol+ / vol- | master volume (16 steps, repeats when held) | same |
| function + fader | the slot's flavor macro (absolute) | same |
| function + play 1 s | back to the start of the bar the song stopped in; again, from a bar's start: back to the song's start (the Play row fills as for the stop). The songs keep their places to each other, a reversed or half-speed slot stays where it is, a latched loop is let go. Not under a MIDI clock | stop (a unit whose vol pair decodes, no key routing: vol+ & vol- 1 s instead; way out) |
| function + play tap, function kept down | | the snap-back hold (below): the home layer's controls until function comes up, then everything they changed returns |
| fwd / rwd tap (a press under 500 ms), no Play loop on | cue the next / previous song, around past either end (a set can turn the cue off; the entries go in groups of 4: Track row = the group number in binary, Track 1 = 1, Track 2 = 2, Tracks 1 + 2 = 3, ...; Play row = its place in the group; 1.5 s) | same |
| function + rwd / fwd tap (a press under 500 ms) | | the song speed one step down / up, on the next beat: an octave, a fifth, a fourth below, x 1, a fourth, a fifth, an octave above (the pitch moves with it, as a tape's, unless the song carries that step baked with the pitch kept: then only the tempo moves; the Play row shows the step: the song speed's row, below; past either end, under a MIDI clock, or where the step would not fit the cost model: the double flash; a song that carries the step baked plays it from its own tracks at x 1's cost: baked speeds, below; a tap tempo is x 1 again; what is asked while the step waits for its beat is counted at the dearer of the two speeds, so it still fits when the step lands; the CPU guard takes it a step back toward x 1 before it cuts a stem, and then holds the steps away from x 1 for 5 s). A chord set: the chords' rocker instead (the two rows below) |
| function + rwd held 500 ms | | never in a chord set (the rocker is the chords'). In the other pad modes where the set has it (the brake option, off by default), and in a granular set always: brake to a stop over 2 beats (the whole mix, in the tuning record's `brake_style`: tape / crush / wash, below); let go: it comes back and rejoins the clock; while it runs the four Play LEDs fade and rise together with the tape's speed, no beat on them (a press let go before 500 ms is the speed's tap above: no press does nothing). In a granular set this is the brake lift: the grains and what the layer turned on end with the brake, a held loop lets go, and the release comes back to the dry mix |
| function + vol+ / vol- | master volume, as anywhere (draw: tap tempo / morph; after a chord strike: the quality picks) | same |
| function + fwd held | | nothing; a granular set on a song with a baked wash: the wash off, it comes in over the set's ramp, at the fader's level; the wash on, the freeze for as long as it is held (each washed stem's bake loops where it is, the other stems play on) |
| rwd / fwd tap | | the Play loop on: its length /2 / x2 (1/32 beat .. 4 bars; shorter: the loop is the part the song is in, no jump). No loop: the cue (the row above) |
| fwd held (rwd held) | mix-in toward the cued song (back to each slot's previous song) | same |
| a jam replaying: any key or fader but the vol keys | | that control is yours for the rest of the replay (jams: playing over a replay); the jam goes on with the others and loops |
| a jam replaying: function + play tap | | stop the replay |
| fwd held, then function | | gesture loop (below): a take begins on the bar line; again: it closes on the bar line and loops |
| rwd held, then function | | the gesture loop goes, on the snap grid (a take: at once) |
| function + track n | strike a chord of the song's key: Tracks 1-4 = chords 1, 4, 5, 6, pairs 1+2 / 3+4 / 2+3 = 2 / 3 / 7 (set setting `chord layout` steps, and a set from before it: chord n, pairs 5 / 6 / 7) | same, snapped to 1/16 |
| granular set: function + fader 1 / 2 / 3 / 4 | | the set's macros; default: the playhead / granulate (a light echo .. the wash) / tone / ring (the band bank) |
| granular set: function + track 1 / 2 / 3 held | | the set's actions on the grains; default: stutter / ring swell / crush (snapped) |
| granular set: function + track 4 | | the hold: the songs loop from the next bar line, again lets the loop go at its end (or, by the set: the freeze) |
| granular set, a song with a baked wash: function + fader 2 (or function + fwd held, the entry) | the level Play starts on: the washed stems are on that level's bakes from the first block, no crossfade (Track 2 lit in the layer); refused (no room for its reads): the double flash, the start dry | the wash's level: the washed stems go there one at a time |
| chord set: function + rocker | the chords' rocker, with or without a strike first. Tap: strum the phrase's next chord (fwd up, rwd down; one strike: that chord); hold: sustain, arpeggiate or ratchet it. No strike in this Function hold: the last phrase goes on from where it stood, and with nothing played yet it is chord 1 of the song's key | same |
| function held, after a strike, rocker held (arpeggio / ratchet): fader 1 / fader 2 | the rate (1/4, 1/8, 1/8T, 1/16, 1/16T, 1/32) / the gate | same, steps on the bar grid |
| function held, after a strike: vol+ / vol- | the song's two quality picks (tap latches, hold momentary) | same |
| function held, after a strike: fader 4 / fader 3 | color (triad, 7th, 9th) / the chord filter or bend (set setting `chord fader 3`) | same |

**Snap-back hold.** Playing: Function + Play tapped, Function kept down. 400 ms after Play
came up with Function still down (and nothing else held), the hold begins: the engine treats
Function as let go (macros keep their values, the faders wait for a move) and the controls are
the home layer's: faders = slot volumes, Track tap / hold = cuts and the 3-key solo, Track held
+ rocker = half speed / reverse, Play = loops (tap, hold, Play
held + rocker). When Function comes up, everything those controls changed returns to
where it was when the hold began: volumes (a 20 ms glide; the faders then wait for a move, as
after any layer), cuts, reverse and half speed, the loop (a loop made inside goes; a latched
loop that was on comes back with its length and place, the songs back inside it in phase). The
return lands on the snap grid like any action (inside the late window, with snap off, or
stopped: at the release). The Play row shows Function's look (dim, the beat lit) while it
holds. Not reachable inside it: macros, chords, pads, cue and the brake (they are
Function's). Left out, because they are not undone: the rocker alone (loop length, cue, mix-in: nothing), the triple-tap reset (a nack). Not
part of it: the master volume (it stays where you put it), macros and punch depths (as they
were), a chord source picked by touch. It lets go by itself, as if Function came up, 25 s
after the last key press inside it (the Play tap that began it counts; a fader move does not)
or 100 s after Function went down, whichever is first (the kit's dead-man resets the device at
30 s of Function with no other key pressed, and at 120 s of one Function hold whatever is
pressed): the Play row blinks through its last 2 s (a key press then gives it 25 s more, up to
the 100), and the controls stay home until Function is let go. A stop ends it at once. The tap itself is still the jam
tap (jams, below): Function let go inside those 400 ms, or another key pressed, makes it one.

**Gesture loops.** Playing: hold the rocker's fwd side, press Function, let both go. A take
begins on the bar line: at once when the press falls inside the late window after one, else on
the next (the Play row blinks until then; what the hands do in the last 1/16 before the line
counts as on it). Play the phrase with every layer as it is. The same key again closes the
take on the bar line by the same rule (a press in the middle of a bar: the take runs to the
end of that bar), and the phrase repeats from there, on the bar clock, while the hands play
something else. A take is 1 to 8 bars; left open it closes by itself at 8. rwd held + Function
drops the loop on the snap grid (inside the late window, or with snap off: at the press); a
take not closed yet goes at once. fwd + Function over a running loop drops it and begins a new
take. A stop ends both.

A take keeps what the controls did, not the keys, so the loop plays whatever layer the hands
are on: a slot's cut (Track tap or hold on the home layer, and a snap-back hold's return), its
volume and its macro (a fader ride keeps a point every 1/16 and plays back as lines between
them, so a slow sweep and a fast slam both come back; faster wiggles than a 1/16 are smoothed),
a punch pad and its release, a hot cue jump, a roll pad's loop with its length changes and its
slip. Every event sits at its place in the bar (256 ticks a beat: 2 ms at 120 BPM, under the
8 ms key scan), so a tempo change, a tap or a MIDI clock keeps the loop on the grid; jumps and
rolls fire on their snap point to the frame. Not kept: chords, the master loop (Play), reverse
and half speed, mix-in, the brake, the 3-key solo, the master volume.

The hand wins. A control the hand moves while the loop plays (a slot's cut, its volume, its
macro, its punch; the pads) is the hand's until the loop's next pass: the loop's events for it
are skipped, the others play on. The next pass was chosen over "until the hand lets go"
because a fader has no release to see, and one rule for keys and faders at a musical place (the
loop's top) is one the player can count on; a Track still down at the wrap, or a fader that
moved in the last 250 ms, keeps its lane one more pass, so nothing comes back under a finger.
A volume whose lane comes back far from where the hand left it (or whose ride begins far from
where it ends) goes to the loop's first point no faster than 3 % of the range in 2 ms.
A punch the loop holds lets go before the hand's punch lands (the hand's is never inverted); a
roll the loop holds goes on as the hand's when the hand presses a pad, and ends when the hand
presses Play (the master loop is the hand's, and the loop's rolls stay out while it is on).
The hand's Function coming up ends the hand's punches and roll, not the loop's. A fader whose
volume or macro the loop moved waits for a move, as after any layer. When the loop goes, what
it holds lets go (punches, a roll) and the cuts it played return to where they were when the
take began; volumes and macros stay where the loop left them until their fader moves.

LEDs (home and Function layers): a take waiting for its bar line, and a loop in its last beat
before the wrap: the Play row blinks (as an armed jam's); taking: only the beat's Play LED,
flickering; looping: the Play row's dark LEDs glow dim (Function's look). The take's start,
its close and the drop flash the Play row once.

A take holds 128 events, 9 of them kept free for the releases of what is held (4 cuts, 4
punches, the roll): a full take nacks once and loops what it has, and nothing held is left
without its release. A punch, a roll or a momentary cut still down when the take closes ends
with the loop. One loop at a time, and no overdub yet: a second pass replaces the first. The
loop is 544 B of the engine's state, paid for by the eMMC driver reading its EXT_CSD into the
write path's idle block at init (512 B of static RAM back): the sp1 build's static RAM is
unchanged. Per block it costs two 64-bit divides while a take or a loop is on (the bar clock),
nothing per sample.

Jams: a recording's log holds the keys and faders, so a replay makes the take and the loop
again, event for event (host test: a jam with a 2-bar loop, replayed twice, every checkpoint).
A jam's start state holds no loop: an armed recording waits for the loop to go, as it waits
for a master loop.

**Key routing** (the set's `key routing` setting, set byte 95; studio: set settings). For a
unit with a broken vol key: `vol+ out` or `vol- out` (default `stock`). The broken key is
ignored, and the working one does both keys' jobs in every row above: a **tap** (released
within 250 ms) is its own action, at the release; a **hold** is the broken key's action from
250 ms, held until the release (so master volume: tap = a step its way, hold = steps the other
way, repeating; the quality picks: tap latches its
own pick, a hold is the other pick, momentary past 500 ms, latched when let go sooner; nothing else sits on the vol keys). Exceptions: in draw with `vol+ out` the taps are tap tempo (timed by
their releases) and a hold is the morph. Restart: track 2 + track 3 + the working key held 2 s (way out,
above). Taps act at their release, up to 250 ms later than stock; nothing rhythmic sits on the
vol keys. What a recording logs is the routed keys, so a jam replays the same on any routing.

**Triple taps** delay nothing: the 1st and 2nd tap act at once as always (play: the loop,
then its release), and a 3rd tap inside the window
replaces its own action with the reset, on the next beat. The
window is musical: the note value nearest 250 ms at the current tempo (1/8 at ~120 bpm, 1/4 at
~60), 250 ms with no tempo, and never longer than the master loop (a rwd tap shortens
it). The tradeoff: a single tap sounds exactly as before (the loop starts at the press, 1 beat
long, so the window runs inside it), but taps 1 and 2 of a triple are heard (a loop that is
released again) before the 3rd lands.

A cut is immediate (a 2 ms ramp, no click). There is no fade-mute option, by design: fade with
the fader, then cut.

**Mix-in** (fwd or rwd held). The faders become crossfaders between each slot's song and
its target: a fader is inert until it crosses the slot's stored blend, then follows it
exactly (leaving 0 starts the new stem, the top completes it; from a fader at the top, go to
the bottom, then back to the top). Letting go parks a half-done crossfade (both stems play;
the slot's volume is the fader again). Inside it:

- **track tap**: swap that slot over one beat, from the next beat; tap again to park / resume.
- **play tap**: take all, one slot per bar from the next bar, in the song's roll order
  (default drums, bass, other, vocals).
- **held 1 bar untouched**: the roll, the same one step per bar; letting go pauses it,
  holding again continues.

The Track row shows each slot's state (dim: old song, bright: new, fast blink: filling), the
Play row the roll's progress. A transition the card or the CPU can't afford (the measured
read rate, 8 voices at most, the CPU cap below) is refused with a double flash of all 8 LEDs
and nothing changes: mix-in and swap crossfade as many slots as fit (with the default table,
one at a time from four 1.0x stems). Take all is all or nothing: it is counted whole before
the first slot moves (every slot on the new song as it would play there, and the dearest
crossfade on the way, as a cued scene is); where that does not fit (two songs at different tempos: four stretched voices and a crossfade),
all four slots change together from the new song's cue, at its own tempo with no crossfade, on the
next bar at least a beat away (stopped: at once); not with a tapped or project tempo, a song
speed other than x 1, a MIDI clock, a brake or the baked wash up: then no slot goes. The roll held
by hand is admitted step by step and tries a refused step again on the next bar, as a slot of
a take all on its way does. When the
slots of one song make up 3 of 4, it leads: the master tempo glides to it over 2 bars. A
song from the list starts on its cue bar, lined up with the master bar.

**Flavor macros** (Function + a fader). Each slot's fader drives one macro, 0 to 1: the
bottom 2 % is the dry slot, bit for bit; leaving it engages what the macro touches (20 ms
fade), returning to it lets go. Pressing Function never moves a macro: each one waits until
its fader moves at least `mac_pickup` (20 of 1023) from where Function found it. The song can store a macro per stem; without one, the stem's
role picks a default. Every macro latches (0.17.0): after Function it holds its value, and lets
go only when its fader is back at the bottom under Function (the vocals' glide back to 0 is gone).
A stored macro has up to 6 targets (each a node param, the blend, the echo send or the DJ
filter), each with its own zone of the travel, curve (lin, sq, sqrt, 4 or 8 steps) and from / to
values. The studio has five presets (performance macros) that resolve to the stem's
chain: wash (echo-verb in, darker, longer, smeared at the top), dub (echo-verb with a high-pass sweep,
resonance, wow, the send at the top), close (the low-pass shuts with resonance, drive, crush in
the last eighth), lift (high-pass rises, echo-verb opens) and throw
(the echo send alone, 0 to full over the travel).

| role | the macro, bottom to top | after Function |
|---|---|---|
| drums | low-pass closing to 300 Hz, resonance, drive, then a beat repeat 1/4 -> 1/16 beat at the top | stays |
| bass | low-pass to 180 Hz, drive, tape wow, a little echo-verb | stays |
| other | blend toward the dirty path, send to the echo-verb, wow | stays |
| vocals | blend toward the dirty path, send to the echo-verb, high-pass to 700 Hz at the top | stays |

The effects: a filter per slot and one for the master (low-pass / high-pass around a center,
a scoop that cuts a band, or the mids band alone), tape color (wow and flutter, drive,
bitcrush, tone; two instances), the echo-verb (on the send bus unless a chain holds it; below),
auto-wah, a sidechain duck, the beat repeat, whammy and granular (in the granular mode only).
Each has one instance (the
filter one per slot, color and whammy two); what runs at once is limited by the CPU cap. An effect that does not fit,
or is busy on another slot, is refused with the double flash and stays off; busy on a cut
slot (by its chain or macro) it moves at once to the slot that asks, and the cut slot asks
for it again when it comes back (refused while the other still holds it). If
a block ever runs over 90 % of the CPU the newest effect fades out. The tape stop (Function +
rwd) takes its time and curve from the same knobs (a beat, curve 1.8, by default).

**Echo-verb** (the chain's "space" node, and what the send bus feeds; it replaces the spring
reverb, which cost 284 cycles a frame on U1 and is gone everywhere: chains, the send, the role
macros and the studio's presets now reach the echo-verb, and the spring's knock and crash
chances went with it). A feedback echo whose repeats pass three allpasses that live inside the
echo's own delay line: f1 decay (feedback 0.2 .. 0.92), f2 tone (the loop's low-pass, 0.5 ..
5.3 kHz: every repeat darker), f3 smear (0: plain repeats; toward the top each repeat is blurred
further, until they run into one long tail), f4 time (60 .. 504 ms; a turn glides, bending the
pitch like a tape echo), vol the mix (on the send bus: the return, wet only). Mono in, the
smear out of phase left and right. Lo-fi by design: the line is 6 KiB of 8-bit mu-law at
12 kHz at either engine rate (a 6 kHz band, ~38 dB SNR), a loud loop clips into the line, and a
tail fades out below about -60 dBFS (which is what lets the send bus idle). `cy_verb` 220
cycles a frame is an estimate from the host's cycles, to be measured on the device: the model
halves it for a 24 kHz song (110, about what it should take there) and so over-charges a
48 kHz song by about 100.

**Whammy** shifts pitch by -24 .. +24 semitones (f1, snapping to whole semitones near them),
gliding there over f2 (0 .. 1 s). f3 adds a 2nd copy at a fixed interval (off, +3, +4, +5, +7,
+12, -12, against the dry), f4 the harmonizer mix: at 0 only the shifted copies, at the top
the dry at full and the copies at half. A 2nd interval costs more CPU; turning it on is
admitted like a latch.

**Granular** plays in the granular mode only (a set's Function + Track mode, below): it left
the stem chains, the flavor macros and the studio's chain editor, and the freeze gesture (Track
held + rwd / fwd) is gone, the mode's Function + Track 4 in its place; Track held + the rocker
is the slot's half speed / reverse. A chain record's node type 3 (granular, in songs packed before) reads as an
empty node, off; the default chain is filter > color > (empty) > space; the other role's wash
macro is the blend, the send to the echo-verb and wow, with no grains under it; the studio's
macro preset full rip is replaced by throw (the echo send alone, bottom to top).
The grains themselves are as before: the window is the last 1.02 s as a 24 kHz mono line,
stored 8-bit (mu-law): about 38 dB of signal to noise and a 12 kHz band, in 24 KiB (shared with
the brake's wash). Up to 8 overlapping Hann grains (a new one every quarter
grain), each read at the pitch (+-24 semitones) with a size of 10 ms .. 1 s, spread (spray,
timing jitter and pan; above 0.4 each grain's pitch scatters, above 0.8 up to 40 % of grains
play an octave up: shimmer), feedback (the wet back into the window, 0 .. 0.95) through a
resonant tone filter, and the mix (dry .. wet, equal power). `cy_grain` is 270.

**The CPU cap** (user decision: refuse, never stutter). One model, from the tuning record's
cost table: the overhead, each voice by state (1.0x, resampling, crossfading; a cut slot's
voice once it is silent costs next to nothing, it is not rendered), the voices' eMMC reads
(`rd_req_us` per request, one per 4 blocks (steady voices are read 4 blocks at a time), + `rd_blk_us` per block: 130 + 120 us
measured on SPIM; four 1.0x stems read ~5.8 % of the CPU) and every engaged effect must stay
within the budget percent (85 %) of the 1,333 cycles of a frame. A voice start
(mix-in, swap, take all, the roll), an un-cut, half speed, an effect latch or a brake (its
style's `cy_brake_*`) that would go over is refused with the double flash, so
there is always room for what plays; a refused brake leaves the voices on their timeline at
1.0x. A cut slot keeps its place: its position runs on and it sounds again
sample-exact. The beat repeat is costed at 390 (its voice re-reads the window at every
repeat; measured on an emulated Cortex-M4, to be replaced by the device's own number).

**Which rule refused.** The double flash looks the same whatever said no, so the engine keeps the
last refusal's rule: the cycle budget (`cpu`, with the model's total a frame as it was asked for,
to set against the cap, 1,133 at 85 %), the card's read rate (`read`), no free voice or song
timeline (`voice`), a song, scene or jam that is missing, broken or still loading (`song`), a jam
pool or a take that is full (`full`), an effect held elsewhere (`busy`: on another target, by the
guard, or the wash's window), the CPU guard taking something (`guard`), not while things stand as
they do (`state`: stopped, no tempo, a loop or a MIDI clock holds it), nothing there to act on
(`empty`: an empty hot cue, no grains, no chord source), the end of a range (`range`), the app
(`app`: a bad tuning record at boot); and whether it fell inside a baked wash's move (1: no stem
had gone yet, 2: on its way). The studio's engine preview shows it in words beside its cycle
counts, the last four kept (`no: over the cpu budget: 1346 of 1133 asked, 1026 playing`; playing
is the model after the refusal). On the device only the profiling build
(`CONFIG_SP1LL_STAGE_PROF`, not a release image) prints it, at the end of its once-a-second
`worst` line: `nackat=` (the refusing line of engine.c), `nackwhy=` (the rule, as named here),
`nackask=` (the cycles asked, 0 unless `cpu`), `nackwash=`; what was playing is the `cpu` line
of the same second (`model=`, `voices=`, `fx=`). It is 6 bytes that were there before (the line
and the padding before it): no RAM in any build. One refusal is kept: of two inside a second
(the preview: inside one reading) the later one shows. Not in the read-out: the read rate's own
numbers.

The model is a guess until measured; the device checks it: when the last 8 blocks took over
90 % of their 2 ms on average, the newest effect fades out (the CPU guard; then not again for
20 ms). A single slow block (an eMMC read, interrupts: U1 shows peaks of 1,200-1,500 a frame
in a mean of 800) is not an overload: the I2S queue holds 4 blocks. 0.16.1 acted on single
blocks over 90 % and faded effects the moment they were engaged. What the guard takes goes with
the double flash (an effect, the band bank; as a refusal does) and stays out: no
latch takes it while it fades, and a macro that engaged it (or drives its send or its beat
repeat) leaves it alone until the macro has been back to its bottom. A chord already releasing is
passed over while anything else is left (its release costs what the held chord did); with
nothing else left its tail is cut. When the guard finds nothing left to fade twice within
250 ms, the voices are the overload: the roll stops, the least-done crossfade's incoming stem fades
out (its fader is inert until the next mix-in); else the song speed goes one step back toward x 1,
at once (the beat keeps its place; what waits for a bar
or a beat still fires on it, at this and any tempo change: as many beats on as before; a roll pad
held across it lets go where the songs would be), and the hand's steps away from x 1 are refused for 5 s after
(the double flash, as a refusal for the CPU); at x 1, a slot at half speed whose voices resample
goes back to full speed (the one that adds the fewest reads, if they fit); only with none of that
left is the last uncut slot cut; each with the double flash. A slot the guard cut comes back by itself: one slot each second the guard has
stayed quiet, when the cap has room for it (no flash); a Track key pressed meanwhile makes the
cut the hand's, and a jam's arm waits for the last one. Through 0.23.0 a releasing chord was
passed over to the end, so the guard cut all four stems while a pad rang out, and they stayed
cut until each Track was tapped.

**CPU report.** The device measures what the model guesses and prints it on its USB console
(the CDC ACM serial port, 2fe3:0004; any terminal, any baud; nothing waits for a host). A line
is written whole or not at all: only while a host holds the port open (DTR, which a terminal or
a serial library sets by opening it), starting 300 ms after the open, so a logger that comes
late gets the kernel's boot banner and then whole lines (through 0.22.0 the first line it got
was the first 24 characters of the boot line run into a later line). Once a second:

```
cpu mean=642 peak=1012 model=731 budget=1133 over=0 fades=0 underruns=0 werr=0 restarts=0 nacks=1 reads=812 rerr=0 rate=1510 voices=4 fx=00401 macros=0,0,0,71 down=0 lost=0 sw=12 gl=0
```

- `mean`, `peak`: the render's cycles a frame over the last second (the DWT cycle counter
  around one 2 ms block, / 96); 1,333 is all of the CPU.
- `model`: what the cost table says the engaged set costs (overhead, voices, reads, effects);
  `budget`: the cap (`budget_pct` of 1,333). A `mean` far above `model` is a cost to raise in
  the tuning record.
- `over`: blocks that took longer than their 2 ms; `fades`: CPU guard fades so far;
  `underruns`: voice reads that came late (so far); `werr`: I2S writes refused; `restarts`:
  times the stream came back after being down; `nacks`: double flashes so far.
- `reads`, `rerr`: eMMC reads and read errors so far; `rate`: the card's measured blocks/s.
- `voices`: voices playing; `fx`: hex mask of what runs: bits 0-13 the effect instances (f1,
  f2, f3, f4, fm, color, color2, verb, wah, duck, brep, shift, shift2, grain), bit 16 a
  sounding chord, 17 brake, 19 the live slot; `macros`: the four flavor macros, %.
- `down`: 1 while the stream is down; `lost`: event lines dropped (more than 8 waiting).
- `lad`: the band bank's shedding step, 0 (all of it) to 3 (12 kHz, 5 bands), 4 (out for a washed stem's crossfade).
- `forced`: song speed steps that landed with a stem's new track not read ahead (below, baked
  speeds: the net). Expected 0: anything else is a fault to report.
- `sw`: of `mean`, the cycles a frame the render thread was switched out for the threads above
  it (the USB stack's cooperative threads); interrupts stay in `mean`. `mean - sw` is the
  engine's own (with interrupts).

Events, one line each:

- `sag key=<t1..t4|play|rwd|fwd|vol-|vol+> before=<f1>,<f2>,<f3>,<f4> during=<f1>,<f2>,<f3>,<f4>`:
  one key of the two ladders held alone for 300 ms (Function may be down: it is not on the
  ladders): the four faders' raw ADC readings from the last scan before the press and under the
  key at the 300 ms mark, for measuring how far each key pulls the fader rail down (the rocker's
  correction, `sag_*` in the tuning record, was fitted from such numbers). At most one line a
  second, once per press; it changes nothing about how faders are read. A fader moved under the
  key, or a press landing inside the scan's own fader read, shows as an outlier.

- `audio down <start|stall|write> rc=<errno>`: the stream stopped (it failed to start, no
  frame clock for 500 ms, or the driver refused a block: an underrun); the engine runs on.
- `audio up after <ms> ms, <n> tries`: it is back.
- `cost <things> <cycles>`: the first time something engages (an effect, several engaged in
  the same block joined with `+`, `chord-pad` / `chord-pluck` / `chord-harm` / `chord-arp`,
  `brake`, `echo`, `live`): the mean cycles a frame of 128 ms after its fade in, less the mean of the
  64 ms before it, measured only while nothing else changes (else the next engage tries
  again). Once per thing per boot. These are the numbers for the tuning record's `cy_*`.
- `boot reason=<why> launcher=<hex> own=<hex> (<why>) handoff=<0|1> count=<n>`: the first line
  a reader gets (before its first report, whenever it opens the port), then once a minute: the reset before this boot as the launcher saw
  it, decoded (`fault`: the launcher's bit 31, from a launcher that passes it; then a plain
  `soft reset (exit or fault)` is an exit; `watchdog`, `lockup`; a fault lands in the
  launcher's safe menu, `reset pin`, `wake from off`, `usb wake`, `power on / brownout`), from
  the RAM handoff (best effort: handoff=0 when the bootloader cleared it; then `own`, this
  app's RESETREAS, decides).

While a host's audio stream is open, a second line: `usb <state> armed=... over=<n> ...
idle=<n>`. The state says why the stream is (not) heard: `refused` (no CPU: tried again each
second), `open` (not cued: nothing is received), `cued` (received and dropped, counted in
`idle`), `wait` / `run` (taken: filling the jitter buffer / playing), `taken` (being released).
`over` counts frames dropped because the jitter buffer was full (the audio side fell behind).

**Lo-fi songs.** The studio can store a song at 24 or 12 kHz (each stored frame is held 2 or
4 frames on the device), at 12 or 8 bits. A lo-fi song (any stem stored lo-fi; the packers
set header byte 504) plays over a tape bed: brown noise on the master while the song leads and
plays, at the tuning record's `bed_lvl` (0 = off; default 717, about -58 dBFS rms before the
master volume; 5732, the top, is 18 dB more), whatever is cut or turned down, silent when stopped.
It is added to the finished mix, under the master volume: the granular window, the band bank and
the echoes do not take it, so a wash never multiplies it (in the window it came back 16 to 21 dB
louder at the wash end of fader 2). A lo-fi song reads 2 or 4 times
fewer blocks and decodes 2 or 4 times fewer frames (host model, 4 stems: decode 131 -> 65 /
32 cycles a frame; reads ~77 -> ~38 / ~19); its voices are costed as 1.0x voices. The tape
bed is in the model at `ENG_BED_CY` (12 cycles a frame, halved at 24 kHz like the rest). On U1 (0.16.0, 24 kHz) a lo-fi
voice measured 77 a frame over a stopped one and 207 resampling; a stopped voice still renders
(~30), so the model, which costs a voice the same stopped or playing, said 699 where U1
measured 765 playing: `cy_voice` is 95 since 0.16.2 (`cy_resample` 225, `cy_xfade` 152 keep
their offsets). Firmware before 0.14.0 refuses a
lo-fi song (its rate check) rather than play it wrong.

**Pad modes and rocker settings (0.20.0).** What Function + Track plays is one set setting
(studio: set settings, `function + track`; set byte 164), exactly one mode at a time:

- **chords** (default): degrees, as above.
- **hot cues**: Function + Track n = the lead song jumps to hot cue n on the snap grid, by the
  same rule as every snapped action (the next grid point, or at once within the late window
  after one, the song placed as if it had jumped on the point; snap off: at the press; its
  position from then, a latched loop moves with it); pairs within 30 ms as the degrees: 1+2 =
  cue 5, 3+4 = cue 6, 2+3 = cue 7. Up to 7 cues a song, placed in the studio on the song's grid
  (upload: `hot cues`, bar or bar.beat) and stored in the song header. An empty cue (or one past
  the end, or a song without a grid): the double flash. The jump reads the cue's first blocks
  ahead from the press; the rest of the ring after it (the sim's read model leaves a short gap
  of a few ms at a far jump, on a 1/16 grid or with no wait at all in more stems than a jump
  on the beat had, as there is less time to read ahead: listen on the device). There is no device gesture to set a cue:
  the device never writes a song header, and every Function + Track combination is the jump.
- **loop rolls**: Function + Track 1 / 2 / 3 / 4 held = a roll of 1/4 (a beat), 1/8, 1/16, 1/32
  from the next grid point (snap), momentary; another pad while one is held changes the length
  at once, letting it go goes back to the one still held. At the release the songs go on where
  they would have been (slip). A master loop latched by the player: the pads nack (stop it
  first). Function up ends the roll too.
- **punch pads**: Function + Track n held = slot n's flavor macro punched in at its stored
  depth; let go and it is back at the bottom. Press and release each land on the snap grid
  (late window, snap off, stopped: at once); a pad let go before its press landed keeps the
  length it was held, counted from that grid point. The macro moves in one step, no glide.
  Several pads punch several slots. The **stored depth** is where the macro last rested above
  the bottom when Function was let go (set it once with Function + fader, bring the fader
  back down under Function: the depth stays), or the value a punch found it at; never set, it
  is the macro's full travel. A macro that is **up** (it latches) is punched the other way:
  the pad takes it out to the bottom while held and the release puts it back where it was (to
  1/255), so a pad always plays the opposite of what the fader left. No fader is read while
  the pad is held; afterwards the fader takes the macro again at its next move, as after any
  layer change. The macro's effects are admitted exactly as under the fader: with no CPU room
  the refused target stays out (the double flash) until the macro is back at the bottom, and
  nothing else changes. Function up ends every punch. These replace the fx throws of 0.20.0
  (a fixed full send to the echo-verb): a set that chose them plays punch pads, and a send
  macro at full depth is that throw.
- **stem stabs** and **key pads**: not played yet (they play chords).
- **granular** (byte 164 = 7): granular on the master mix; below.

**The song speed's row.** While Function is held (not in a lane's drawing), and for 1 s from a
step's landing or the reset's way back to x 1 at home and in a latched layer, the Play row shows
the song speed on its floor, the beat's bright dot stepping across on top as ever:

```
         Play 1  2    3    4
  x 1      dim  dim  dim  dim     (Function's row as it always was)
  -1       off  dim  dim  dim
  -2       off  off  dim  dim
  -3       off  off  off  dim
  +1       dim  dim  dim  half
  +2       dim  dim  half half
  +3       dim  half half half
```

Slower: the light leaves from Play 1; faster: it grows from Play 4; the count of LEDs that are
not dim is the count of steps. It shows the step asked from the tap on, before its beat; a
refused step leaves the row and gives the double flash. The brake reads differently: the whole
row at one level, fading with the tape.

**Baked speeds.** A song can carry itself again at song speed steps (`tools/sprl_song.py pack
--speeds -1,2`, the studio's `packSong` `speeds`): every stem, and every track of its wash, once
more at each step named, resampled when the song is packed. Where a step lands on such a song (it
needs a grid) the player goes to that step's tracks and plays them at x 1: no resampling, the
cost of x 1, so the step is taken where the resampled one is refused for the cap, and the wash
goes with it, raised, ridden or frozen as at x 1. It sounds as the resampled step does (the same
curve, applied before the tracks are stored instead of after; the stems less than a frame apart
from the resampled run). Everything else is as at any speed: loops, hot cues, the snap-back, half
speed and reverse, the brake, the note track, a jam and its replay. The step lands on its beat as
a cut from one track to the same music on the other, with no gap: the new tracks' first 8 blocks
a stem are read between the tap and the beat, behind the reads the music in play needs, and a
step whose blocks are not there on its beat lands on the next one (a tap closer than about 20 ms
to a beat, 50 ms where a read takes 4 audio blocks). A step that still waits after 4 beats lands
on that beat all the same: a stem whose blocks are not there is cut for the turn (a block's
ramp, back when its ring is full) and the landing is counted (`forced` on the console line). A half-speed or reversed slot is read ahead too, from
its own place (where it will be on the beat, on the way it goes at its rate; a reversed slot's loop is the same bars on the new tracks), and a Play loop's
blocks through the loop's end to its start. Stems held in the freeze are not
touched: they stay on their loop, on the track it was made on, and take the step's tracks when
the freeze lets go. A step tapped before a brake, inside it (fwd with rwd held) or in the tape start
after it waits for it: it lands on a beat after the tape start, resampled or from its tracks. A step the song does
not carry is resampled as before and may be refused. The card pays: a song with all six steps is
about 8 times its size.

In the studio the song plate has them ("baked speeds"): six keys, a step each, lit where the song
carries it, and a line with what each lit step and all of them add on the card (the tracks, the
wash's among them, and the table's further blocks); an upload the card has no room for is refused
with the size, and sends nothing. A choice beside the keys says how the tracks are made.
Tape-style: the packer's resampling, above. Pitch kept: a time stretch made in the studio, the key
stays (header byte 199 bit 7): the phase vocoder on every stem, or by choice overlap-add on every
stem, or overlap-add on the drums and the vocoder on the rest; each stretched stem is brought to
its stem's level, its peaks held under full scale by a limiter (never clipped), and stored as its
x 1 track is (mono, lo-fi, bits). The wash at such a step is rendered from the stretched stems, so
its grains follow the stretched song; it is not the x 1 wash stretched. The packers take such
tracks as `speedTracks` (`packSong`) / `speed_tracks` (`sprl_song.pack`): a step's stems and wash
tracks, of the frames the tape-style ones have, stored in their place. The player plays a baked
step's tracks as they are, whichever way they were made. The plan is the song's, kept in the
browser by its stems (their names and lengths; a plan kept by a title before is still found by it).
The upload is refused before any work where the card's catalog has no place for the image, counted
by the packer's own layout (`songLayout` in `song.mjs`: `packSong` takes its table and pad from it
and refuses an image of another length). The engine preview, loaded again while it plays (an edit
packed, a seek, the loop's start), goes on at the song speed's step and with the cuts it had: the
renderer reports both, and they are put back by the keys a hand would press, before play. The wash plate's audition says where its speed step is baked, and plays a
step baked pitch kept from the stretched stems (made once, kept until the song, the step or the
method changes).

**Baked wash.** A song uploaded from the studio with a wash baked in (its wash plate, "bake into
the upload") carries, for each stem that is in the wash, up to 8 tracks ("bakes") of that stem
washed ever deeper: each is the stem's dry share and its wash together, so the device plays it in
the stem's place, in the stem's slot. The studio makes every track as loud as its stem (a make-up: one gain a washed
stem and level for the whole song, measured on eight 5 s windows spread over where the stem
sounds, 0 to 12 dB, a level's gain on top), so a deeper level is not a quieter one and nothing
in a track's level follows the music; the levels' settings are filled in the studio from two
sounds (a shallow one and a deep one, a set of knobs each) and a depth curve between them along
the fader (level k of n at the fader's k / n; the device knows only the levels); what the grains get has first gone through the wash's cut
curve (2 to 6 points, 20 Hz to 20 kHz and 0 to 48 dB down, joined stepped, linear or curved, a
neighbor no more than 24 dB an octave away: a cascade of up to 60 sections fitted to that line
by least squares (the places next to a point weighing 4 x), so the response goes through the points, also at a corner near the top of what a 24 kHz song holds, and a high-pass to nothing below a
first point on the floor, and under any curve a fixed one at 14 Hz so nothing below 20 Hz
reaches the grains; the low cut knob of before is six points on its own response;
`render/render.h` has the filter, and the studio draws its response from the same numbers); the studio's audition makes a wash a stem the same way,
with the same gains, so it is the sum of the tracks the device plays, through the device's
master at the volume a start has (its gain and soft limiter: the engine's own code). A song upload never sends the set: the studio reads
the card's set with the song list, and where a song with a baked wash meets a set that is not granular (or no set: chords), the upload's
line and the card's line say so and that the set is to be uploaded from the set plate. In a granular set such a song's Function layer is the
wash's, in place of the live grains: fader 2 picks the level (its bottom the stems themselves,
then the nearest level). Stopped, the level is taken at once and is what Play starts on (the stems'
voices go to their bakes where the song stands: nothing sounds, so no second voice and no crossfade;
the devices' amounts and scenes set while stopped are on from the first block too; a stop keeps the
wash where it is). The voices go when the fader has rested 60 ms, or at Play if it comes sooner:
then the washed stems are heard when their bakes are read, 12 ms after the others on the host. Playing, a move goes to the level the fader rests on, the washed stems one at
a time in the song's roll order: a stem's new track is opened in its slot, the two crossfade
(equal power, the move's 250 ms shared out among the washed stems, 12 ms a stem at least) once its
ring is full, then the next stem. There is never more than one voice above the four slots', and
with every stem at its level a washed song costs what the dry song costs; a washed stem itself is
not read while its bake plays. A level change of 4 washed stems takes about 0.3 s (286 ms on the
host model, plus the card's time to fill four rings). A washed stem stays its own: at home its
Track key cuts its bake, its fader levels it and its LED is its slot's; reverse and half speed act
on it as on the stem, and so do its slot's chain, pan and send: the bake's voice renders into its
slot as the stem's does, and a level change keeps the chain's state (both voices of the crossfade
feed the one chain). Faders 1, 3 and 4 are space, color and ring. The ring is on the wash's bus
only (so on the dry share of a stem that is partly in, too): while the bus has something of its
own on it (the ring, or color and space when the set has them on the wash only) a washed stem's
slot goes there after its chain, by the share of it that reads a bake (a move from the stem ramps
it with the crossfade); with nothing on the bus the slot goes into the mix as any other. Each is
an amount of the device's one sound (its settings: the device with the amount all the way up), and
its two scenes are the two halves of that range: in the first the fader's travel goes from nothing
to half; in the second the fader's bottom (8 of 255) is nothing and above it the travel goes from
just over half (128 of 255) to all. So a scene never changes what the device sounds like, and each
half has the whole travel. The Track key under the fader swaps
the scene at the press (a tap stays, a hold is only while held; a second scene's LED blinks on the
beat): the amount goes to the same fader place's in the other half, 2 of 255 a block (the largest
jump in an eighth of a second), nothing dipped and no tail cut. A set can give each device a second
sound instead (`wash.second` beside `wash.devices` in the set json, not in the studio's plate): then
each scene is its own sound over the fader's whole travel, and a swap dips the device for a block
and cuts its tail. In the layer, held or latched, the Track keys are these scene keys: a washed stem is cut at
home. Track 2 tapped holds a bar loop (the bakes loop with the song); held 2 s it arms the lift
(its LED flickers), fired by the Function release, by the next Function tap in a latched layer, or
by itself 2 bars on: every device at its bottom and in its first scene, the stems dry again (one
at a time), the loop let go. The brake (Function + rwd held) lifts too: the devices go at once,
the bakes brake as the stems do, and the stems are dry again after the tape start. Function + fwd
held with the wash off brings it in over a beat (shared out among the washed stems), at the
fader's level or with the fader at its bottom at the deepest level (the fader takes over when it
reaches it); with the wash on it freezes it while held: each washed stem's bake loops its next
quarter second, there and back (no seam, no second voice), the other stems play on, and at the
release the stems come back onto the song one at a time (a reversed or half-speed slot is not
frozen). A level is refused only where the stems on it would not fit, whatever was brought up first:
where a stem's crossfade has no voice, no read rate or no room under the cap, after the ring's
whole ladder (its last step takes the ring out for the crossfades; a ride does not take the ladder at all), the washed stems go to the
level in place: cut as a Track key cuts, their voices put on the level's tracks where they stand
(no second voice), and back when the track is read: 16 to 28 ms after the eighth note with a read served every
audio block (the host), about 12 ms more for every block a read takes longer. In place is a cut, so it is put in time:
the stems go on the next eighth note of the master's grid (with no tempo known: of the nominal
one), to the level the fader has then. A ride where there is no room cuts on the eighth notes,
two a beat at most, about 4 a second at 120 BPM (a cut on every level passed was a tremolo off the
beat, 12 a second under a 2 Hz ride); a fader that comes to rest has its level by the next eighth
note. A ride too fast to stay 60 ms on a level cuts on the eighth notes too, to the level under
the fader then, and with room as without: a fader on its way for 250 ms with no 60 ms of rest on a
level is a ride and goes in place on the eighth notes (with room it moved nothing: a crossfade
waited for a rest that never came); one throw to a level, and a ride slow enough to rest (once
a second), crossfade as ever (a level holds
until the fader is 0.6 of a step away, and past its edge by no less than 25 of 1023 (the fader's
noise and a quarter: with 5 levels or more a tenth of a step is less), so noise at a level's edge does not flip it). Stopped,
the stems are put on the level with no sound to cut. That needs only what
the level itself needs: its tracks' read rate, and the ring it starts where the ring's fader is
up (the ring down its ladder for it). Where that does not fit the level is refused before any stem
has gone (the nack, once), and is asked again every 250 ms without one for as long as the fader
has that level: when the room is back (the song speed back to x 1, a device down, a stem cut) it
goes by itself. The way down to the dry stems is never refused. So the wash, the ring, space,
color and the song speed can come in any order: where they fit together the end is the same and
nothing is refused; where they do not, the first that does not fit when it is asked is refused,
and what is asked after it goes in if it fits, except that the wash is never refused for the
ring: where the stems on a level do not fit beside the ring (running, or at rest and started by
them) the ring goes out for them, no flash, and is back by itself when there is room. Space and
color are a hand's amounts and are not taken away for the wash. The ring is asked with its whole
cost when its fader comes up. The song speed's step takes the
ring down its ladder too. While a move is on its way (a stem between two
levels, a freeze held, the stems on their way back from one: about a second) what would raise the
read rate or take a voice is refused as busy, the double flash: the song speed's step up, a slot back
from half speed, a mix-in, a swap, a roll or take, the master record's arming. A roll already on its
way waits for the move with no flash; a move begins once a speed step or a tempo glide on its way up
has landed; a freeze is refused where its way back would have no voice or no read rate. So a move's
later stems find the room its first one had (a lo-fi stem's switch asks for a lo-fi voice's blocks a
second, half a 48 kHz voice's). Two things can still take that room inside a move: the card's
measured read rate dropping, and an effect that takes the last of the processor's cap between two
stems. Then the rest of the move goes in place; where the level itself no longer fits (the read
rate) it is refused: it nacks once and tries again every 250 ms without,
after 2 s it is given up and the stems that went come back to the level the others are on (to
the dry stems: in place where a crossfade has no room), and the level the fader has then is asked again every
250 ms without a nack, as a move refused before a stem went: it lands when the room is back. While the move stands
still like this (no stem crossfading) nothing is refused as busy: what is asked then may be what
makes its room (the song speed back to x 1). The triple-tap reset is never refused as busy. Until the rate (or the
cap's room) is back the stems may rest on two levels; they are on one within 2.5 s of that. At a
song change each stem's wash goes with its stem: a slot the roll, a take, a scene or the hand
brings to the next song plays that song's bake of its stem at the level the wash is at (that
song's top level at most), or the stem itself where that song has it not washed; slots still on
the song before keep their bakes. A next song without bakes: the washed stems still on the song
before play their bakes on, the layer stays and the fader still picks their levels, until they are
mixed out or the wash is down; from then on that song has the live granular layer below. A song
baked by an older studio (one track a level for all the washed stems together) plays dry: bake it
again. Set settings: the entry's level and length, the devices' sounds,
and whether color and space are on the whole mix or on the wash only (CONTRACTS, set bytes
173-175, 178-184, 479-487, 497, 500; byte 498 is reserved). A set made when a device had two scenes
of its own plays its first as the device's sound (the second's bytes are not read), and a jam
recorded then replays its layer's moves by this rule.

The wash's movers: up to three slow movements a set gives the wash (`wash.movers`, set bytes
501-506), each a shape (sine, saw, square with eased edges, random: a glide from one value to the
next), a period from 0.3 s to 60 s, an amount and what it moves: the washed stems' level (down by
up to 12 dB), their pan (odd and even slots opposite ways), their DJ filter, or the space's wet,
the color's drive, wow and crush, the ring's wet. They are free-running: counted on the engine's
blocks, so a loop, a seek, a level change or a stop does not start them again, and a jam's replay
moves as its take did. A stem is moved by the share of it that plays a bake: nothing with the wash
down, in and out with a level move's crossfade. A device is moved down from where its fader has
it and back, in proportion (a fader at its bottom: nothing), never above the amount the hand
set, however many movers and the drift move it; so a mover brings no device up and asks the cap
for nothing but its own cycles (2 a frame on a device). A mover on the stems costs nothing with
the wash down and, with it up, 5 cycles, 2 more a washed stem it pans, and for the filter a DJ
filter on each washed stem's slot (28 each on a 24 kHz song), all in the cost model: asked for
with the set as if the wash were up (the ring goes down its ladder first; no room: the double
flash once and that mover stays off for the set), and the DJ filters again each time the wash
has come up (no room then: no flash, that slot's filter is not moved until there is; the ring
comes first: no filter is taken while the ring is down its ladder or a device waits for room). A device
the cap refused or the guard took is not moved until it is back. A set that names none has none;
a mover whose shape or target is `null` is off, in both packers. In the studio they are the wash
plate's "movers" page (section 4, beside wash, ring, color and space): a group a mover with its
shape (off turns it off), what it moves, its amount and its period in seconds, and a line under
each with how often it comes round and what it costs. They are the set's: sent with the set
upload, not with a song.

The drift, under the movers and always there on a song with a baked wash: the layer's devices are
never quite still. Three slow triangles at paces that do not line up move the space's wet (19 s,
down by 20 % of its amount and back), the color's drive, wow and crush (27.1 s, 16 %) and the
ring's wet (41.3 s, 20 %) below where the faders have them, in proportion: a fader at its bottom is not
moved, nothing is brought up, and so nothing is asked of the cap and nothing can be refused. It
runs on the engine's blocks as the movers do; the movers act on top of it. Over a minute of a
held wash on the host the mix's level moved by less than half a dB against the same without
(measured when the drift went both ways around the amount; not measured again since it goes down only).

**Granular mode.** One granular voice on the whole mix, after the cuts and the slots' chains,
before the rest of the master chain: cut a stem and it stays out of the grains. While the set
plays, the 1.02 s window keeps rolling as a history of the mix,
written the way granular writes it. Under Function
the faders are the mode's, each waiting for a move like a macro (the flavor macros and chords
are not played in this mode). On a song with a baked wash
the layer finds its faders where they stood as volumes, mostly at the top, and takes one only by a
deliberate move: 20 of 1023 away from where it was found, for 14 ms (a spike is no move: a contact's glitch of up to 12 ms, once or repeated,
a slow drift is followed and takes nothing). One pulled down is not taken on its way (its device
would come up near full for the length of the pull): it is taken at the bottom, once it turns up
again by 20, or where it comes to rest above the bottom, which means "this much": 110 ms after a
pull at a hand's speed (two steps of 20 within 60 ms anywhere in its last 300 ms: a hand that
slows into its stop is still a hand, and its end a clear stop), 250 ms after a slower one (a
creep, which may be going on); Function let go inside that rest takes it then. Taken
by any of these, the device's amount goes to the fader from where it is, 2 of 255 a block (the
whole range in a quarter second, less for less), whether the fader moves on or not, and then
follows it (8 a block at most): never a jump. The wash's level goes there by its move. A steady
pull slower than 20 of 1023 in 250 ms (the whole travel in about 13 s) rests on its way, and a
pause of 110 ms in a pull at a hand's speed is a rest: taken there, by the glide. The 20 is the
fader's noise limit, not yet measured on a device: noise of +-12 at rest takes nothing, +-16 took
a fader in 4 of 40 runs of 10 s (by the glide). The same for space, the wash's level, color and ring.
(A jam recorded before this rule with such a pull in it replays differently from there.) Each fader is a macro and Track 1 / 2 / 3 held are actions, both
defined by the set (the studio's set settings, `granular fader n` / `granular track n`); a set
that defines none plays these:

| fader | default macro |
|---|---|
| 1 | **playhead**: where in the window the grains read. Top: at the write head (now); bottom: a window back |
| 2 | **granulate**: the bottom 2 % is dry and nothing runs; above it granular latches on the master (20 ms in) over the window as it is. The travel goes from a light echo to the wash, 4 grains at once all the way: the mix over the lower half (dry .. grains only, equal power); over the whole travel the size (40 ms .. 0.79 s: from 100 new grains a second to about 5), the scan (the song's speed .. 0.18 of it) and the spread (spray, pan, a detune of up to 0.4 semitones; it stops below the shimmer, so no grain jumps up a note); from 3/8 of the travel keep (0 .. 0.91 of it a turn: the window holds what it held and the new audio comes in under it); over the upper half feedback (0 .. 0.49), the echo-verb (0 .. 0.65, its tone down from 2.0 to 1.2 kHz), reversed grains (0 .. 1 in 4) and drift |
| 3 | **tone**: rests at its center; below it a resonant low-pass on what feeds back, above it a high-pass |
| 4 | **ring**: the band bank. Its wet over the lower half (0 .. 0.9), its decay over the whole travel (0.3 .. 0.95), its waves over the upper half |

| Track held | default action |
|---|---|
| 1 | **stutter**: 20 ms grains at the song's speed, no spread, all wet, fed back at 0.85 |
| 2 | **ring swell**: the band bank all wet at a long decay |
| 3 | **crush**: tape color on the master after the grains, drive 0.8, crush 0.6 |

**The cloud.** The grains read a rolling 1.02 s of the mix. What makes them an echo or a wash
is where they read it and how many overlap:
- **scan**: the read point's speed against the song's. At 255 (1x) it stays where the playhead
  put it, a fixed time behind the newest audio: every grain is the same delay, which is an
  echo. Below, it falls behind, so the grains stretch the audio out (0: it stands still while
  the window rolls under it). At the window's oldest audio it turns around and comes back at
  the same speed, and turns again at the playhead: a bounce, never a jump (the grains playing
  end under their own envelopes, the next spawn on the way back) and never past the write
  head. The window keeps rolling under it, so the material follows the song (or the held
  loop). The window is the limit: one pass is at most 1.02 s of audio, lasting 1.02 s / (1 -
  scan) (5.7 s at 0.18x), then the way back; with scan 0 the audio under the read point is
  replaced every 1.02 s. Leave the song (Track 4's freeze) holds one window for as long as it
  is held.
- **density**: the grains sounding at once, 1 .. 8 (a new one every size / that many; 4 is
  what a set without it plays). At 8 with the spread's timing jitter about 6.6 sound on
  average, 8 at most; the cost is the granular's own (`cy_grain` is 8 grains), so nothing is
  added to the model.
- **reverse**: the chance a grain plays backward. **intervals**: the chance a grain plays
  another note (2 in 4 of those an octave down, 1 in 4 a fifth up, 1 in 4 an octave up).
  **drift**: the read point wanders, smoothly and at random (a new place to head for every
  256 ms), up to a quarter of the window either way.
- **keep**: sound on sound. What the window held a turn (1.02 s) ago stays under the new
  audio, at equal power (0: none; 255: 0.975 of it a turn, the new audio at 0.22), low-passed
  at 4.6 kHz a turn, so what stays gets darker as it gets older. With the song stopped or cut
  the window fades to silence (from full scale at the top of keep: about 100 s).
  It costs one more table read a window sample (48 a block).
- the spread, as before: position spray, timing jitter, pan, a detune of up to +-0.6
  semitones from 0.4, an octave-up shimmer from 0.8.
Not in this round: a grain rate or size locked to the beat (the size is a time, the rate is
size / density), an envelope skew, and the wet as a send (the mix is a crossfade).

**The map** (set bytes 192-478, 287 B a set): 7 records of 41 B, faders 1-4 then Track 1-3. A
record is a flags byte (bit 0: this record is set, else the default above; bit 1: a fader is
bipolar, an action is latched) and up to 10 targets of 4 B in the flavor macros' layout: the
param, the zone of the fader's travel and the curve, from, to. A fader's target runs from ..
to over its zone; a bipolar fader rests at from in its center, reaches to at the top and the
mirror of it at the bottom (pitch from 128 to 192: an octave either way). An action's targets
jump to their to while the Track is held and return at the release, both on the snap grid like
punch pads (a gesture loop keeps them as it keeps punches); a latched action is toggled by the
press. With no grains running an action is the double flash. The params, each 0-255: playhead,
mix, size, pitch, spread, feedback, tone, scan, reverse, intervals, drift, density, keep (the
grains; the last six above, their param numbers 24-29); bank pitch, bank decay, bank tone, bank
wet, bank waves, bank wave rate, bank noise, bank noise rate (the band bank, below); color
drive, color wow, color crush, color tone (tape color on the master after the grains: on while
drive, wow or crush is above 0); echo-verb mix, decay, tone, smear, time (the echo-verb on the
master: on while its mix is above 0; a stem's send to it is taken back for it, below). What a target turns on
is admitted like any latch; refused, the double flash, and it stays out until its values are
back at 0. Values come in this order: the defaults (bank, color and echo-verb off), the four
faders' macros, the actions held; a later one wins a param both move. A gesture loop keeps a
fader's ride as it keeps a flavor macro's. A jam does not store the map: it replays with the
map of the set that is loaded.

Function + Track 4 is the hold, by the set's `granular hold` (byte 176):

- **hold the song** (default): from the next bar line the songs loop (the master loop,
  latched; `granular loop`, byte 177: 4 bars, 2 or 1) and the window keeps rolling on the
  loop, so the section stays while it is washed out and brought back. Track 4 again: the loop
  lets go in its last block and the song carries on past it, no jump (once more before that
  takes the release back). One loop at a time: over a loop of the player's own, or without a
  tempo, the double flash; Play releases it like any latched loop.
- **leave the song**: a freeze. The window stops being written, the stems stop rendering
  (each slot as a cut: its position runs on, its voice costs `cy_cut`), and the lead song's
  frame at the last bar line is the marker. Track 4 again: on the next bar line the song is
  back at the marker, in phase, and the grains go (20 ms); until the line the freeze holds;
  pressed once more before it, or without a tempo: at once. Frozen, the grains are all wet
  whatever the macro says. A stop clears the freeze and its marker. After the return the
  macro stays out until its fader has been at the bottom.

**The layer latched.** Two clean Function taps (each under 500 ms with no other key pressed in
it, the second press within 500 ms of the first tap's release; a fader that moves under a
resting hand spoils nothing) latch the mode's layer: the faders are the mode's macros
and Track 1-3 its actions, Track 4 the hold, with no Function held, so a long wash needs no
held key. The same two taps let it go: the actions held end, the macros keep their values,
and the volumes wait for their faders (the usual pickup); coming in, the macros wait the same
way. Latched, the Play row is lit with the beat as a dark step across it. Function held still
does what it does (Function + Play held 1 s stops, the rocker, the jam tap), a Track key held
under a Function tap keeps its action, and Track 1 + Track 4 and the Function-alone reset are
the device's as ever. The stems cannot be cut by their Track keys while it is latched. The
gesture is the draw context's first half (a tap, then a press): in a granular set the second
press let go as a tap toggles the latch, and held past 500 ms with no other key it opens the draw
context (a key pressed under it first: the Function layer as ever, no draw). In any set the
draw context's first tap may now last up to 500 ms and its press come up to 500 ms later (250
and 300 before); outside a granular set a fader move between them still calls it off. The
once-a-second console line ends with `gl=1` while the layer is latched. A jam's start lets the layer go, so a jam replays from the home layer.

**The dead-man under Function.** Function held with nothing else touched resets after 30 s
(the device's rule). A key press under it restarts that count, and so does a fader ridden
under it: a move of the macros' pickup (20 of 1023) or more from where the fader stood at the
Function press or at its last counted move. A still fader's noise never counts. Whatever is
pressed or moved, one Function hold ends at 120 s.

LEDs under Function: Track 1-3 lit while their action is held, dim while grains run; Track 4
lit while the hold is on, blinking while its release (or the freeze's return) waits for its
line.

**The grains come first.** In a granular set, when the CPU is short the grains win over the
stems' effects (in any other set the newest effect goes first, as before).
- Asked for with no room, the grains (and what the map turns on: the band bank, the echo-verb,
  tape color on the master) take back the stems' effects: a chain effect or a macro's effect on
  a slot, or the send bus, the dearest first, one at a time. Each fades out as the guard's
  does (20 ms) and the request comes in when the fade is over, with no flash. Only with every
  stem dry and still no room is it refused with the double flash (and stays out until its
  value has been back at its bottom).
- A stem effect taken back does not return by itself: a macro's stays out until the macro has
  been back at its bottom and is raised again, exactly as after the guard.
- The guard (a measured overload) sheds in this order: the stems' effects (the dearest first)
  until the stems are dry, then the band bank, then the echo-verb, then tape color on the
  master, then the grains; a slot is cut only after that, as in any set.
- A stem cut by hand frees its cycles at once: with a 48 kHz song and 4 stems playing the
  band bank does not fit beside the grains (the double flash); cut two stems, bring fader 4
  back to its bottom and up again, and it does.

**Band bank.** Ten resonant bands on the grains: two-pole band-pass resonators, run at 24 kHz
on the grains' mono sum at either engine rate, even bands to the left, odd to the right. The
bands sit on the lead song's key: stacked thirds of its scale (major or minor) over 2.6 octaves
from the tonic between F#2 and F3, tuned with the song (its play ratio and its note track's
tuning); a song with no key (key confidence 0) gets root, fourth and fifth of three octaves
from A2. Its values: pitch (the whole bank -24 .. +24 semitones, in semitone steps), decay
(the ring, 3 ms .. 2 s), tone (a tilt across the bands: level in the middle, the low bands
below it, the high ones above), wet (the grains .. the bands), waves (each band's level moved
by a sine, each band 0.3 of a turn after the one below) with its rate (free 0.05 .. 10 Hz, or
a turn every 16, 8, 4, 2, 1, 1/2, 1/4, 1/8 beats, locked to the bar), noise (each band's
level wandering at random, smoothly) with its rate (0.1 .. 20 new levels a second). Levels
and coefficients move once a block (2 ms), the sum has a soft ceiling, and it is lo-fi by
design. It runs while its wet is above 0 and the grains are on, admitted on its own at
`ENG_BANK_CY` (200 cycles a frame at 48 kHz and at 24: 197 measured on a device, not halved at 24 kHz
since its rate does not change); refused, the double flash, and it stays out until its wet
has been back at 0. It goes with the grains. As a baked wash's ring it rests while it has
nothing to ring on: no stem reads a bake and its tail is over (no band can put a quarter of a
16-bit step into the sum: about 5 s after a full-scale click at a long decay). At rest it is
neither run nor counted; the first stem's move onto a bake is asked for with the ring it starts.

The bank's shedding ladder hides refusals that are a few cycles short: where the cap has no room
the bank gets cheaper instead, a step at a time. Step 1: its bands at 12 kHz (the same notes and
ring, no step in the sound; counted 40 cycles less, free at once). Step 2 and 3: 8, then 5 of the
10 bands driven, the quietest let go first (the bank has no pluck, so no oldest string); a band let
go fades out in 30 ms and is then neither run nor counted (5 a band at 12 kHz: 10 and 15 more
cycles; what asked waits the 30 ms for them), and rings up from silence when it is driven again.
Step 4 is a washed stem's crossfade's alone: no band driven and the ring's wet out with their
fade, the bank then neither run nor counted; it comes back as the others do. So the wash moves
with the ring up at any song speed, in whichever order the two faders came up (the ring's fader up
first, and the first stem's move onto a bake was asked for with the whole ring and refused at any
speed but x 1; the wash first, and it was not): the ring is out for the crossfades where they do
not fit beside it. Never in a ride: a move asked while the wash's fader is on its way (it moved
more than its noise within the last 60 ms) does not count the ring as room and goes in place on
the eighth note, the ring untouched; only a move the fader has rested on takes the ring out. The ladder is taken by a washed stem's crossfade that does not fit, by a device of the
wash's layer (or the bank itself) coming up with no room, and by the CPU guard before it fades or
cuts anything (no flash; a ring that is out for a wash move or at rest is not what the guard
takes next: it frees nothing). A step comes back 40 ms after the last step either way (a band's fade
of 30 ms and 10 more: sooner, a step would be counted on bands still fading) when no wash move
or song speed is on its way, the wash's fader has not moved for 500 ms and the cap has room for
it, so after a level move the ring is full again about 0.6 s after the fader (it was 4 s), and a
second move inside that half second finds the ring still out: it does not come back between the
two and go out again. Always a rung at a time, on a move to the dry stems (where the ring rests)
too; 10 s after a guard's step, where the model was wrong: a wash move inside those 10 s takes
the ring out and back to the guard's rung, no further. The same 10 s when the guard takes
anything else while the ring is down its ladder: what it took is not room for the ring. The
ring's fader down and up inside the 10 s brings the ring back on the guard's rung, not above. A wash
move the guard took is asked again by the fader's next move, and by itself after those 10 s.
The bank off: all of it. The ring's fader
brought up on a song with a baked wash where the ring has no room: the ring is on and out (the
ladder's last rung, no band), said with the double flash once, and comes back by itself as the
room allows, as a ring the wash took out does; it is not refused until the fader has been down. The
console's cpu line shows the step as `lad=`. With space, color and ring up on a 24 kHz song of
four stems a level move is 15 over the cap at the full bank and 25 under at step 1.

The CPU: granular is admitted at `cy_grain` (270) like any latch; refused, the double flash
once, and the macro stays out until it has been back at its bottom. Rolling over four 48 kHz
stems the model says 1,076 of 1,133 (820 - the history's 14 + 270): nothing else fits. Frozen
(leave the song), the four stems cost `cy_cut` instead of `cy_voice` (4 x 85 back): 736, so
the crush action's color (165) fits. When the freeze ends the stems come back as soon as the
cap has room: what the master chain holds beside the grains lets go first, then the grains.
The CPU guard taking the grains ends the mode's hold on the master the same way, with the
double flash: fader 2 then does nothing until it has been at its bottom (pushed up from where
it stands it brings nothing in; the first time, before any refusal or fade, a move of the
pickup up or down from wherever it stands takes it). In a granular set the wash brake plays as crush.

The home rocker tap with no Play loop on (byte 165): **cue** (default: fwd = next set-list item,
rwd = previous) or **nothing** (the rocker hold stays mix-in; with the loop on the tap is its length). Function + rwd held (byte 172): **nothing** (default) or the **brake**; a granular set brakes either way (the brake lift), and a chord set's Function + rocker is always the chords' (no brake there, whatever byte 172 says). A chord set's rocker needs no strike first: the press takes the chord layer as a strike does (the sound admitted, faders 3 and 4 the chord's), and plays the next chord of the last phrase (the phrase and the place in it are kept from the Function hold before; a strike starts a new phrase), or chord 1 when nothing has been struck since the song was loaded. The song and the set store no first chord, so it is always chord 1; a song with no key plays it in C major, as its strikes do. The first press is a strum in every tap setting (a walk has no voicing to move before a chord sounds) and starts no arpeggio in a walk setting. The rocker tap in a chord set (byte 166):
**strum** (default), **voicing walk** (fwd = the lowest tone an octave up, rwd = the highest an
octave down) or **octave** (up / down); in the two walks the press moves the voicing at once (the
sounding chord retunes, later strikes lead from it) and the rocker does not strum or arpeggiate.
Bass walk is not played yet. The rocker hold after a strike (the rocker hold setting, byte 77,
and byte 167; a song's chord sound may name its own): **sustain** (default), **arpeggiate**, or
**ratchet**: the whole chord struck again every step, on the tones it already holds, so it costs
what the held chord costs. While an arpeggio or a ratchet runs (the rocker held past a tap),
fader 1 is its rate and fader 2 its gate. The rate has six positions, bottom to top: 1/4, 1/8,
1/8T, 1/16, 1/16T, 1/32, on the bar grid; a new one takes over at the next step,
so the pattern stays in time. The gate is the tone's length, 1/8 of the step at the bottom (a
stab) to all of it at the top (the stem arpeggio's own steps stay tied; its ratchet takes the
gate). Both are absolute and start from the song: the arp rate of its chord sound and half a
step, until the fader has moved the macro pickup (20 of 1023) from where it was at the strike,
under the rocker or before it. So a device whose tuning freezes the faders under the rocker
(`rocker_faders` off; the default reads them, corrected) plays the positions the faders rest
at: set them under Function before the rocker, or under it for the next hold (the read after
the release counts). Under Function alone faders 1 and 2 still move their macros; under the
stepping hold they do not, and when it ends each macro waits for a move from where its fader
is, like after a layer change. The swing setting does not move these steps. A jam's start state keeps the pad mode and rocker
settings, so a replay plays what was recorded whatever the set says now. No cycles of their own
(hot cues and rolls move the timeline, a throw is the send bus); RAM 128 bytes (hot cues 12 B per
song held, the pad state).

**Pan (0.19.0).** Each stem has a pan, set in the studio and stored with the song (default
center; header bytes 505-507). A mono stem pans as a point (constant power: -3 dB per side at the
center, normalized to 1 there, so a hard pan is +3 dB on its side and off on the other); a stereo
stem pans as a balance (the far side comes down to off, the near side stays at 1, so a hard pan
keeps one channel of the stem). Pan is also a target: a flavor macro's slot param `pan` (an
offset on the stored pan, the whole width over its from / to) and a modulation lane's `pan`
binding (one slot or all four). So the live pan gesture is **Function + fader n** on a stem whose
macro has a pan target, with the macro's fader safety (held until the fader moves, then the
grid-timed glide; pickup hint). There is no dedicated pan gesture: every layer whose faders read
(home volume, Function macros and chord color / bend, draw points, mix-in crossfade) is taken,
and faders do not read under Track, Play or vol (the rail). A panned slot renders apart (a gain
pair per frame, ramped per block): 4 cycles a frame in the model (`ENG_PAN_CY`, an estimate),
counted while the slot is off center; RAM 12 bytes a slot.

**Lo-fi per stem (0.19.0).** Each stem can have its own rate (48, 24 or 12 kHz) and bit depth
(16, 12 or 8, baked in by the studio): a crunchy 12 kHz drum stem next to clean 48 kHz vocals.
The mix rate rule: the mix runs at 24 kHz only when every stem of the playing song(s) is lo-fi
(24 or 12; `lofi_24k` on), else at 48 kHz, where each lo-fi stem's stored frames are held 2 or 4
frames, sample-exact. Per voice: a 24 kHz stem decodes and reads half a 48 kHz stem's (decode ~32
-> 16 cycles a frame, reads ~19 -> ~10), a 12 kHz stem a quarter; the voice's render is a 48 kHz
voice's while the mix is at 48. The studio's cost line and admission count each stem at its own
rate. A song whose stems share one rate is written as before (header version 1); stems at two or
more rates make a version 2 header that firmware before 0.19.0 refuses (its version check) rather
than play wrong.

**24 kHz mix (0.16.3).** A lo-fi song mixes at 24 kHz: voices, chains, splits, echo out and the
brake render one sample per 24 kHz frame (a 12 kHz song holds each stored frame for 2), and a
half-band upsampler (Kaiser, 4 taps a side: flat to 8 kHz within 0.06 dB, -0.9 dB at 9.6 kHz, images 20 dB down at 14.4 kHz and 43 dB from 16 kHz; a silent mix is not filtered at all)
takes the mix to 48 kHz before the master gain and limiter. The chord voice, the live take and
the limiter stay at 48 kHz (a live take puts the whole mix at 48 kHz while it plays). Effects keep
their sound at either rate (time constants, delays and the beat clock follow the rate; host test:
each effect's wet within 2 dB). The cost model halves each rendered item, a voice but for its
decode share (`cy_vdec` 16): a voice 95 -> 56, resampling 225 -> 121, + `cy_up` 16; 4 lo-fi stems
leave 516 cycles a frame for effects where 0.16.2 left 376. Existing lo-fi songs get it as they
are (no re-upload); `lofi_24k` 0 in the tuning record turns it off. The output is 0.17 ms later
than at 48 kHz, and a delay effect's tail glitches once where the mix changes rate. An effect
latched in a 24 kHz mix is admitted at what it costs there (its table cost halved, rounded up:
the beat repeat 195 of its 390), and so are the send bus under the echo-verb, a filter's dearer
mode and a chain's split and blend; before, admission asked for the 48 kHz cost while the model
counted half of it once the effect ran, so a lo-fi mix refused what it had room for.

**Bake (0.17.0, studio).** Static nodes a stem has on at its start (a filter without LFO, color,
the echo-verb, auto-wah as a follower, whammy; before the split and not moved by
the stem's macro) can be rendered into the stem's audio before upload, by the engine's own
effect code (render.wasm), at the song's engine rate. The chain record loses those nodes, so the
device spends nothing on them.

**Chains.** Each stem carries a chain in its song header (the studio writes it; none = the
default: filter > color > (empty) > space, all off, so the stem plays dry until a macro
engages a node). Up to 4 nodes in any order, each with its params and an "on at start" flag,
and one split between any two nodes: the nodes before it feed both paths, the ones after it
only the dirty path, and the blend sums `(1 - blend) clean + blend dirty`. With a crossover
(LR2 or LR4, 40 Hz - 2 kHz) only the highs go dirty and the lows stay clean; the clean path
is delayed by the dirty nodes' fixed latency (a color's wow line), so the two sum flat. When
a stem takes a slot (the end of a switch's crossfade, or a cut) its chain loads: the "on at
start" nodes are admitted in chain order; one whose effect is busy on another slot or does
not fit stays off (the double flash). A load never takes an effect from another slot. A
change of order, split or crossover crossfades the slot over 20 ms each way; params of a node
that stays on glide over a beat. The beat repeat's
retrigger and stutter fire by chance (their page 2 f3 / f4), rolled on the node's grid (1/32
beat .. 1 bar) while the effect is on, from a fixed seed: the same session plays the same
fires. At its bottom a macro leaves the chain as loaded.

After Function (or a mix-in) the faders hold their values until moved `mac_pickup` (20 of
1023) from where they were left, as the macros do; a move then glides to the fader, landing on
the next 1/16 of the beat at least 30 ms later. In a granular set a
volume does not go to its fader: the fader is where the wash's layer left it, far from the
volume (a glide to it took a stem down while the hand pushed its fader up). From its first move
the volume goes with the hand, every move scaled from where the fader and the volume are then, by
the part of the fader's travel left that way: down, it reaches 0 where the fader does; up, it
reaches full where the fader does; a hand that turns around scales the other way from there.
Never against the hand, never faster than 3 % of the range in 2 ms, and the fader's noise at rest
moves nothing; once the two meet (at an end of the travel) it is the plain fader again. Where
little travel is left (a fader near an end) the volume moves steeply over it. The faders read nothing while a Track, Play or
vol key is down (the rail). A fader moved under one on the same layer (a volume at home, a macro
or a draw point inside one Function hold) is taken when the key is let go: its first read
after the release is not acted on, and once it has held still for two scans (or the next read
agrees within 8 of 1023; at the latest 60 ms after the release) the value glides to the fader
in 20 ms, no pickup. So a cut rhythm on the Tracks and a fader ride overlap: the ride catches
up in every gap. A value that was already waiting, or a layer that ended with the key (a Track
pressed inside Function and let go after it), still holds until its fader moves.
At the song's end the list's next song plays by itself (one cued by hand comes first); after the
last one it stops and rewinds. Under a MIDI clock, in a jam, with a key held, or where the change
above does not go, it stops and rewinds. A read the card can't keep up with fades the slot out and
back in, in time.

**Chords.** Function + a Track strikes a chord of the lead song's key, in the sound the song
names (its header's chord field; none = no chords). The strike arms the chord keys until
Function is let go. Which chord a key strikes is the set's `chord layout` (studio: set
settings; set byte 169): wide (a set packed now) = degrees 1, 4, 5, 6 on Tracks 1-4 and 2 / 3 /
7 on the pairs 1+2 / 3+4 / 2+3; steps (and a set from before the setting) = degree n on Track
n, the pairs 5 / 6 / 7. The strikes of one Function hold are a phrase: the first 8 degrees
struck (a pair is one; a 9th strike sounds and is not kept), and each rocker press strums the
phrase's next chord, fwd up and rwd down alike stepping on, around at the end; the first press
after a strike plays the phrase from its first chord. With one strike that is the same chord
at every press, as before the phrase. A rocker hold (sustain, arpeggio, ratchet), the faders
and the quality picks act on the chord the press stepped to; the first strike of a new
Function hold starts a fresh phrase, and a rocker press before any strike plays the kept one on
(the rocker settings, above). A jam's log needs nothing new for it (the keys replay). Fader 3 after a strike is
the set's `chord fader 3` (studio: set settings; set byte 171): filter (a set packed now) or
bend (a set from before the setting). The chord filter is a resonant low-pass (a 2-pole state
variable filter) on the chord alone: the fader's top is open, its bottom closed, 70 Hz x 2^(8
x position), so 17.9 kHz down to 70 Hz. The resonance is fixed, Q = 2.0 (`CHF_DAMP` in
engine.c, 128 / Q; tune it by ear there), eased in from none (Q 0.707) over the top eighth of
the fader, so fully open is the chord unfiltered. It is open at the arm and waits for the
fader to move (the macro pickup), follows it with the pickup glide and then by at most 1/12
octave a 2 ms block (`CHF_SLEW`), stays where it is left while the chord rings, and is open
again at the next Function hold. It runs in the pad's own low-pass state (the pad's filter
takes the lower of its tone and the fader's cutoff, and the resonance: nothing more to pay,
and untouched it is bit for bit the pad with bend); the other sounds run the same filter over
their sum for `ENG_CHF_CY` = 25 cycles a frame more (an estimate from the pad filter's inner
loop, to be measured on hardware), which the admission counts. No new static RAM (three bytes
in a padding hole of the chord state) and no effect instance: the chain filters, tape color,
spring, wah and whammy instances are each latched to a slot, the send or the master by a chain
or a macro, and a chord bus through one of them would need a new target in that routing with
its busy refusals, so only filter and bend are choices. Sounds: pad (2 detuned saws a tone through one filter), pluck (a plucked
string), and two that play a stem: the harmonizer (the source stem pitch-shifted to the chord
tones, following the song's note track) and the stem arpeggio (the same shift, one tone at a
time on the arp grid). The arpeggio runs up, down, up-down or random (from a fixed seed: the
same session plays the same notes) over 1 .. 4 octaves. The stem source is the song's choice,
the slot of a held Track (Function pressed while one Track is held), or the last-touched slot;
its Track flashes when it changes. A chord is admitted like a latch against the CPU cap and
refused with the double flash when it does not fit; a held chord the CPU guard (or a late audio
block) takes away flashes the same way. Costs (cycles a frame): pad 320 (measured on U1: cost
lines 284 and 319; 216, a static model's, through 0.23.0), pluck 155, harmonizer 300, stem
arpeggio 78 (the pluck and the arpeggio still the static model's, to be measured on hardware).
With four 1.0x stems of a 48 kHz song playing (the model: 820 of 1,133) the pad does not fit
and the strike is refused; with one slot cut, or on a lo-fi song, it does. The set setting
`chord replaces` (studio: set settings; set byte 170; `other` in a set packed now, off in one
from before it) makes that cut itself: the strike that admits the chord is admitted against
the cap as if the slot playing the lead song's "other" stem (no such slot: the chord source
slot, else slot 4) were cut, and that slot is cut, like a Track key's cut, on the strike's grid
point, as the chord sounds (the model counts it cut from the admission: until the grid point
the chord sounds nothing; refused anyway: nothing is cut). A cut slot's voice is skipped (no decode, no render; its reads and its
position run on), 10 cycles in the model against 95 for a 1.0x voice (225 resampling), so the
pad over four stems is 820 - 85 + 320 = 1,055 of 1,133 and fits. On U1 a playing mix measured
831 mean with no slot cut and 734 / 655 / 504 / 415 with 1 / 2 / 3 / 4 cut: about 100 a slot,
more than the model credits. The slot's chain and macro effects are not freed by a cut (they
run on silence, their tails ring, and they stay in the model). When the chord has rung out the
slot comes back in phase, by the un-cut's admission without the flash (no room: it comes back
by itself later, like a slot the CPU guard cut). A slot the hand cut is the hand's: the chord
does not take it or return it, and a Track key pressed on the chord's slot makes the cut the
hand's. A harmonizer or stem arpeggio whose source is that slot cuts nothing. A re-voice (a
quality pick, the color fader, a pair) leaves a tone that is already releasing alone: through
0.23.0 it came back up at the retune and rang on after every key was let go. Slice, sample and streamed-sample sounds are not built: a strike with
one of them is refused.

**Note track.** An optional extent after the stems: one pitch class and a confidence a 1/16
beat (or every 50 ms for a song without a grid), plus a cents offset for the whole song. The
stem sounds read it ahead of the play point; without one they shift by the chord alone.

The studio's sp-1ll page writes the chord field and its params, the note track (a pitch
tracker on the pitched stems), each stem's chain (an editor, presets kept in the browser with
json export / import) and, with a project tempo set there, songs pre-stretched to it (pitch
kept: they play at 1.0 and in their stored key), and the set record (performance panel).
Not yet: the slice and sample sounds.

**Set tempo** (the performance drawer's plate; the project tempo is the set tempo): a song is
counted at a ratio of it, 1:1, 2:1 or 1:2 (auto: the least stretch of the three) or by hand 3:2,
2:3, 4:3, 3:4, and stored stretched by what that takes: the header's BPM is the set tempo, a beat
of the grid is the ratio's worth of the song's beats, bytes 500-503 keep the tempo it was counted
at before and bits 5-7 of the tempo flags the ratio (so the plate reads a stored song's own tempo
back; the device reads neither). Split the difference sets the tempo at which the most stretched
song of the set list is stretched the least, each at the ratio it has. A stretch and shift past
half or double is said in the plate and the song panel, and is not uploaded. The key check compares neighbors of the set list (the same key, a fifth
apart, relative major / minor fit) and names the smallest shift (up to 6 semitones either way)
that fits; the shift is baked with the stretch, the header's key and the note track's pitch
classes move with it (the drums stem is not shifted; a song uploaded as one mix is, whole). The
studio is the only way to bake a ratio or a shift: `tools/sprl_song.py` has neither. A plan goes
by the song's title. The list's tempos and keys are the cards' headers' (detected, or set by
hand at upload); a by-hand value, ratio or shift chosen there is a plan kept with the set in the
browser, used and dropped when the song's stems are uploaded again. The detected tempo and beat
phase are fitted to the onsets of the whole song (the tempo kept to 0.01 BPM), so the grid holds
to the last bar. The stretcher keeps every strong drum hit as a 1:1 copy at its stretched time
(onsets by the rise of the energy or of the differenced energy, sharp or over 8 ms, the loudest
first; a hit too close to a louder one rides in its copy, off by its distance x the stretch).
Known limit: a soft hit that rises less than 8x over a noisy floor is not an onset and can sit up
to 10 ms off (one hit of 1740 in three test songs, 7.4 ms). Tonal stems go through the phase
vocoder, a frame on an attack out of quiet keeping its phases (less pre-echo on bass notes).

**A folder of songs** (the page's section 6; the SP-1 can't read a flash drive itself, so the
drive goes in the computer): pick or drop a folder. Files named as stems (`drums`, `bass`,
`other`, `vocals`, alone or after a `name - ` / `name_` prefix) that share a folder and a prefix
are one song with those roles; every other audio file is one mix (in the desktop studio, a
tick splits each mix into stems first, one at a time). The queue runs the songs one after
another unattended through the same steps as one song: detection as found, the tempo default,
project tempo, chord sound and lo-fi row as set, default chains. Each row shows queued /
splitting / analyzing / uploading / done / failed and why. A song whose catalog entry (all but
its place) is on the card already is skipped; a full card stops the queue with the rest queued;
cancel stops after the current step; "retry failed" runs the failed ones again.

**Modulation lanes.** Four lanes, all running, each a source bound to one parameter:
- sources: a drawn shape (4 points, morph step .. smooth), a follower (a slot's or the
  master's peak, -48..0 dBFS, attack / release), random (sample and hold .. glide, fixed seed)
  or an envelope (on the grid or on a slot's transients: fast vs slow follower, +6 dB over it,
  above -40 dBFS, 50 ms hold-off; threshold and floor are set-record bytes);
- rate 4 bars .. 1/32 (+ triplet), bar-locked to the master clock; depth -1..1 in 1/8;
- bindings: a slot's or all slots' volume, DJ filter, echo send or blend, a flavor macro,
  or one knob of a node on a slot (filter mode excepted), one knob of an effect on the master
  (all slots + node: the effect type), the chord sound's level or tone. Every move is ramped
  (no steps).
- cost (cycles a frame, admitted like a latch): 2 a lane, +3 for all slots, +3 a followed
  source; a blend lane on a slot without a split + the blend (50). 4 all-slots lanes following 4 slots = 32.
  Followers read the voices' decoded frames (every 4th, before gain and inserts).

They come from the set record: the catalog entry with the set flag, block 0 (format in
`docs/CONTRACTS.md` §12.4; the studio's performance panel uploads one, `tools/sprl_song.py`'s
`set` / `sim-put-set` make one). Without one, the 4 lanes are drawn shapes, unbound:
drawable, silent.

**Set list and scenes.** The set record's list: songs (each with an optional role swap: slot
n takes the stem of another role), scenes and separators (cueing steps over them). A song
whose header no longer matches its uid is skipped; a list with no playable song falls back to
the catalog. Its settings: snap, grid, late window and swing (below), rocker hold, chord source, pickup hint,
granular capture, the scene transition, and the project tempo (the master tempo: a tap
overrides it, the lead follows it). A cued scene is taken with take all: it is admitted whole (the read rate and
the CPU cap of its end state plus its crossfades; refused: a nack, nothing changes), then
its slots go to their songs and stems from the next bar by the set's scene transition: roll
(the default: one slot a bar, 1-beat crossfades), all on the bar (every slot's 1-beat
crossfade from that bar) or cut (every slot on that bar, no crossfade); stopped: at once. Each
takes its reverse / half speed, its chain override and its macro position (ramped over a
beat); a slot marked keep stays as it is, and so does an empty one (or one whose song is
gone): it keeps what plays. At its first bar: the master
loop, the BPM (none under a project tempo), the lead, the lane overrides. A scene never
moves a volume; a swap or fader mix-in on a cued scene brings in that slot's song and stem
only. One scene is in
RAM at a time (read from the card when cued). A new set drops the device draws made on the
old one.

**Jams.** Function + Play tapped (a Play press under 500 ms, `JAM_TAP_BLOCKS`; from there to
the 1 s stop hold it does nothing), Function let go within 400 ms of Play (`SB_BLOCKS`; held
longer it is the snap-back hold, controls; both windows were 250 ms through 0.23.0, shorter
than a hand's press), arms a recording at the Function release (stopped:
at the Play release): the Play row blinks until
the next bar where nothing is held, pending or moving, then all 8 LEDs light 300 ms and it
records (bar 1 of each bar: a double flash). The same tap stops it; it is saved to the jam pool
(all 8 blink 3 times; no pool, or a full one: a nack). The log holds the inputs (keys with their
snap offsets, faders, the read rate, the CPU guard's refusals), outcomes (nacks, underruns) and
a checkpoint of the engine state every second; a start state block is written first. Writes
run on the eMMC thread between the song reads through a 256 B ring the audio thread fills
(full: dropped and counted, never waited on). Jams are listed after the set list, newest first
(every engine version), and the set record can place them; taking a cued jam (fwd + Play)
lands on the next bar (the mix plays on until then; stopped: at once), cuts to its start state
and re-performs it, checking every checkpoint (triple flash on bar 1). The Function + Play tap
stops it, the vol keys are the master volume. A recording cut by a power loss
is kept at the next boot up to its last written block. Exit, restart and power-off save a
recording first. The studio's jams panel makes the pool (512 MiB), lists, downloads and
renders jams. A jam carries the engine's playback version, raised whenever a change makes a log
replay differently: a jam of another version still plays, but may sound different (the serial
line `jam N: playback version V, this sp-1ll plays W`; the studio marks it `other engine
version`). Jams from before 0.15.0 all count as another version (a backspin recorded on 0.13
now replays as echo out). Version 7 (0.18.0): each song has its own uid (the header's crc32;
before, every song had the same one), which the replay's checkpoints cover: a version 6 jam
plays the same, but its checkpoints no longer match. Version 8 (0.19.0): echo out and the wash
on the 8-bit line with its history. Version 9 (0.21.0): the cue goes around past either
end, and the CPU guard passes a releasing chord over and, with nothing left, sheds a voice (a
jam that pressed Function + vol past an end, or met the guard, replays differently). Version
10: a fader moved under a Track, Play or vol key on the same layer is taken at the release
(above); before, it held until moved again. A hot cue jumps on the snap grid (before: always
on the next beat), and a hot-cue pair whose first key acted at once is placed from that key's
grid point. Punch pads replace the fx throws (a jam that threw replays as punches). Faders 1
and 2 set a rocker hold's rate and gate after a strike (a jam that moved them in a Function
hold with a strike, then arpeggiated, replays at their rate and gate). The Function + Play
tap acts at the Function release, and with Function kept down 400 ms it is the snap-back hold
(a jam that tapped and kept Function down replays the hold: its keys on the home layer, undone
at the release). The vol pair held 1 s stops (a jam can only hold one from a unit whose pair
decodes; there a Function + Play hold did not stop, which a replay on another unit does).
Version 11: the snap-back hold lets go by itself 25 s after its last key press or 100 s after
Function went down (before: after 16 bars or 20 s; a jam with a hold longer than that replays
its end at the new limits). A rocker side held, then Function, is the gesture loop's key
(controls; before: nothing. A jam that pressed it replays with a take or a drop).
Version 12: the CPU guard cuts a releasing chord's tail before it cuts a stem, and a slot it
cut comes back by itself (a jam whose guard cut stems replays with them back a second later);
the pad is admitted at 320 (a jam that struck it over four playing stems replays the refusal);
a re-voice leaves a releasing tone alone (a jam where one rang on replays it ending). Version 24:
a baked wash is a track a washed stem, moved to a stem at a time (a jam that raised a baked wash
replays differently, and its song has to be baked again). Version 25: a chord set's Function +
rocker plays chords with no strike before it (a jam that pressed it there replays with chords);
a 24 kHz mix admits an effect at its cost at that rate (a jam whose effect was refused in a lo-fi
mix for its 48 kHz cost replays with it on). Version 26: a stem's switch asks the read rate for a
lo-fi voice's blocks, as the rate counts them (a jam whose wash move or mix-in was refused in a lo-fi
song at a raised speed replays with it); a Track held with the rocker leaves the cut as it found it
(a jam that set a cut slot's speed that way replayed with the slot un-cut); inside a baked wash's
level move the speed's step up, a slot back from half speed, a mix-in, a swap, a roll or take and the
master record are refused, a move waits for a speed step on its way up, and a freeze with no room
for its way back is refused (a jam that played one of these there replays without it); a wash's
level set while stopped is taken there (a start after it has no move).

**Snap.** A snapped action (a loop, a chord or strum, a beat repeat, a loop roll, a
hot cue, a punch and its release, a snap-back hold's return) waits for the next point of the grid (default 1/16), except within the late window
(default 30 ms, at most half a step) after a point: then it acts at once and counts as that
point. The set's snap setting is a dial to turn down with practice: **on** (the default, as
described); **loose**: a press within the same window before a point also acts at the press
and stays where it was played, so only a press far from every point is moved (narrow the late
window to tighten it); **off**: every press acts where the hand put it. **Swing** (straight,
54, 58, 62, 66 %) moves the 1/16 grid's off points later, 66 % being a triplet feel; the
windows move with them. It applies to the 1/16 snap grid only: other grids, the fader glide's
landing, roll and beat-repeat slices stay straight.

**The replay loops.** A replayed jam comes round: at the first bar line after its end it starts
again from its first gesture, with no stop and no gap (the songs' places at its start are read
ahead; not read by the bar line: the loop comes a bar later, never an underrun), and goes round
until it is stopped. Its length is the take rounded up to whole bars. A take ended up to 30 ms
after a bar line (the set's late window) ends on that line: the loop comes 40 ms past it, each
round begun as far into the take, the rounds as long as its bars (a card too slow to read the
place in that time: the next line). The tap that ended the recording is not played: its Function
is let go at the take's end, so up to the bar line the unit is on the home layer. Other keys the
take holds at its end are let go at the loop point, and everything the take changed goes back to
where it began (volumes, macros, cuts, reverse and half speed, the song speed by its own step on
a beat, a loop, the layer, a wash: down by its own move). What rings on rings on: effect tails,
the grains and the ring are not cut. The checkpoints are checked in the first round only. A
round is whole 2 ms blocks, so it may come up to 2 ms off a bar, the same every round.
Only a take on one set of songs at one tempo loops: one with a song change in it, one across a
tapped tempo or recorded under a MIDI clock, and an overdub's pass, play once and stop.

**Playing over a replay.** A key or fader is yours from the first time you press or move it,
for the rest of the replay: the jam's own moves of it are dropped, and the loop point leaves it
as you have it. A fader: its volume, and under Function its macro (fader 2 in a granular set:
the wash's level). A Track key: its slot's cut, reverse and half speed. Function: the layer, and
what you do in it. The rocker (either side takes both): the cue and, under Function, the song
speed; the loop then comes on the bars of your tempo. Play: the loop it makes stays over the
loop point. A key the jam is holding when you press it is held by you from there. While the jam
holds Function a fader you move lands in that layer. There is no way to give a control back but
to take the jam again. The vol keys stay the master volume and take nothing (the jam's own
volume steps start again each round, yours stay). Function + Play tapped stops, as before; held
under your own Function it does nothing. On a unit whose vol pair is the stop, the pair held 1 s
stops the replay too. A song you mix in: the jam cannot come round on it, so at the next loop point
the replay is over and the music plays on, every control yours, nothing stopped or flashed. The
power-off hold counts only your own Function, never one the jam holds.

**Master record** (the set's `master record` setting, off by default). A jam then also records
what is heard: the output after the limiter, IMA-ADPCM (the song format's 512 B blocks, a
greedy encoder in the audio thread), ~175 MB an hour. Arming takes voices 7-8 (their caches
become a 16 KiB write ring, 337 ms) and the read and CPU room of two voices, so at most 6
voices play while it records; when that room is not there, the arm nacks. The eMMC thread
writes the ring out in runs of 16 blocks beside the log; a ring that fills drops a block
(counted, marked in the next block as a gap: silence in the download), audio never waits. A
pool too full for the audio drops it (counted) and keeps the log. The serial line after `jam N
saved` says `jam N audio: B blocks, gaps G (ring R, card C)`. The replay re-performs the log
under the same reserve. The studio lists such a jam as `recording`, downloads the recording as
a WAV (`recording wav`), and its `render wav` compares the device's recording with the
render through the same encoder (byte for byte when the device and the render agree).

**Overdub.** Cue a jam (a rocker tap), arm (Function + Play tap: with a jam cued the arm waits
for the take, the Play row blinking), then take it (fwd + Play): the jam re-performs its log
and records a new jam at the same time. The first touch of a key or fader takes that control
over for the rest of the pass (latch): from then on the log's events for it are dropped and
your hand plays it; controls you never touch go on from the log. The pass ends at the jam's
end, or at your Function + Play tap; the new jam is saved (3 blinks), listed newest first, and
the old one stays as it was. An overdub holds voices 7-8 as the master record does (their
caches hold its buffers), so at most 6 voices play in it; with the master record on it records
the audio too. The studio lists it as `overdub`.

**Jam editor** (studio, a jam's `edit`). The jam's gestures (a key down with nothing held to
all keys up again, with every fader move inside it; faders moved with no key held on their
own), each at its bar and beat. Quantize (all, or the selected: 1/4 to 1/32, triplets,
strength, swing) moves a gesture's first key down toward the grid, the gesture rigidly with
it; faders with no key held never move. Move, duplicate and delete take whole gestures (a
warning when one runs into another and changes its meaning); trim end ends the jam at a bar.
Every edit is re-performed by the engine in the browser (an overdub pass with no hand): its
outcomes and checkpoints are the engine's own, a recording is left out. Play renders from a
snapshot every 8 bars (a bar range, looped if asked); export renders the mix (24-bit) or one
track: slots 1-4 (each after its chain), chord, send return, master fx (the mix minus the
rest). `send back` writes the edited jam into the pool as a new jam (installer 0.10.0 or
later), listed as `edited`; the original stays.

**Brake.** Function + rwd held slows the whole mix to a stop over 2 beats (the tape knobs:
stop time, start time, curve); let go, it comes back over half a beat and lands on the clock
(each stem fades in at its timeline's frame, as if the song had run on). It works on the
master bus, after the chains and the master effects, in one of three sounds (the
tuning record's `brake_style`; records before 0.16.2 have no such field and play tape):

- `0` tape (default): the mix slows down, its pitch falling with the speed, to silence. Its
  blocks are rendered at the source rate (the stems run on at 1.0x, detached from the clock,
  so a slowing brake renders fewer blocks) and resampled once on the bus, linear between
  frames: at 1/2 speed the interpolation's softness is masked by the slowdown; quiet below
  1/16 speed.
- `1` crush: the mix keeps time; its bits (16 -> 2) and its rate (a sample held up to 32
  frames) fall with the speed, and it fades out over the last quarter: nothing at the stop.
- `2` wash: the mix keeps time; it washes out into grains of its last 100-300 ms (two
  triangle grains of 50-100 ms, one an octave up, in granular's window as a 24 kHz mono line)
  whose feedback rises from 0.3 to 0.9 while the dry goes (gone at half the ramp), then fades
  out over the last quarter. Its line starts empty at the press, so its first grains are the
  mix since the press. With granular engaged (its window taken) it plays as crush. Values above 2
  are kept for later styles; this firmware plays them as tape.

**The wash's line.** The wash's line is granular's 24 KiB window, stored as 8-bit mu-law like
granular's: 1.02 s of the mix, mono at 24 kHz, written only while a wash runs (granular is
refused while it does). Echo out (Function + fwd, 0.13 to 0.26) is gone, and with it the
line's running history of the mix while nothing used it: nothing is written to the window
outside a wash, granular or a granular set.

Each style is admitted like a latch at its own cost: `cy_brake_tape` 60, `cy_brake_crush` 50,
`cy_brake_wash` 130 cycles a frame on top of the mix (estimates from the host model and the M4
listing with margin; re-measure with the `cost brake` line: a 4-stem lo-fi song at mean ~765
leaves room for all three). Bit-depth reduction alone would not cut the
brake's CPU (the work is per frame, not per bit): crush is a sound, not a saving. 0.16.1's brake
resampled every voice with 4-point Hermite on the per-voice loop (+130 a voice: +519 on U1 for 4
lo-fi stems, refused with a nack on the measured table); on the bus it is one linear resampler
for the whole mix.

**USB audio in.** sp-1ll is a USB sound card (one stereo input, 48 kHz 16-bit) and a USB-MIDI
device beside its console, same ID as before (2fe3:0004; the console's port name is unchanged).
Pick `sp-1ll` as the audio output on a phone or computer; the host's stream becomes a live
input: with it open and admitted, a rwd tap with nothing cued (or from the first entry)
cues `live` (no LED of its own yet), and fwd + Track N takes it into slot N, the slot's song
voice fading out. The live slot plays through its
fader, chain and the master; it sounds while the transport is stopped too. A take onto another
slot moves it; a song taken into its slot releases it.
The host's volume keys set the input's gain (1 dB steps, mute). A clock loop follows the host's
48 kHz (the reader plays the jitter buffer's PCM 4 ms behind the input, linear between
frames: the ratio stays within 500 ppm of 1; no codec), so latency is about 5 ms; when the host stops sending the slot fades out and waits, and comes
back on the next packet. The host's packets are received only once `live` is cued or taken (an
open stream that is not cued costs nothing). Receiving costs about 240 cycles a frame on the USB
stack, checked at the cue (no room: a nack). The take replaces the slot's stem at no more than
its cost (`ENG_CY_LIVE` 80, an estimate: re-measure with the `cost live` line; a stem is 95), so
it fits next to 3 other playing stems. If the mix is over the budget all the same, the take
sheds in the CPU guard's order (the newest effect or chord, then the brake)
instead of refusing; only no free voice for its buffer is a nack. While a stream is
open the console prints a `usb ...` line a second beside the `cpu` line (CPU report). Jams do not record the live input (a replay
releases it).

**MIDI clock in.** A DAW (or any USB-MIDI host) that sends its clock to `sp-1ll` holds the
master tempo, over a tap, the project tempo and the lead song's BPM. Each clock is stamped as it
arrives; a least-squares fit over the last 4 beats of clocks gives the BPM, set at the 3rd,
6th, 12th and 24th clock, then at most twice a second, with the grid continuous through every
change (gridded songs follow it as they follow any tempo). While playing, each change also
trims the BPM by up to 4 % to pull the beat onto the DAW's: on every 24th clock counted from
the Start (or from the Song Position), and from the first clock heard when the clock came
while playing. Start: the songs locate to bar 1 (their cue point) and play on the next clock;
Stop: stop at once; a Song Position while stopped locates the songs there, and Continue plays
from it on the next clock (with none, from where they stopped). Taps nack while a clock holds.
No clock for 250 ms: it lets go, and the master glides back to the project tempo (or the
lead's BPM) over 2 bars. Notes and CCs are ignored. A clock costs `cy_midi` (12 cycles a frame:
the stock USB driver's wake-ups, 80 messages a second at 200 BPM) while it holds. The console
prints `midi clock holds, B BPM` when it takes and every 2 s, `midi clock let go` when it goes.
Host tests: a DAW clock with USB-frame jitter at 60-200 BPM holds the master within 0.07 BPM and
the beat within 0.25 ms of the clocks' arrival from the first beat (clock running before the
Start; from the 3rd beat when the clock starts with the Start). A jam logs the clock's tempo and
transport changes as outcomes and replays them, with or without a clock at the replay. A Start
or Continue to where the songs are not has to read first: the songs come in up to a read
later than the bar (an underrun's fade-in). A Song Position sent while stopped (a DAW sends one
when its playhead moves) locates at once, so the reads are done by the Continue.

**Draw context.** Function tapped (under 250 ms, nothing else touched), then pressed again
within 300 ms and held. The LEDs sweep up; the faders draw the selected lane's 4 points
(absolute, each held until moved), Track 1-4 shows the points and a tap selects the lane (it
blinks twice), Play shows the playing segment. Rocker tap: rate slower / faster (the Play row
shows it one of 8, dim others for a triplet). vol-: shape step <-> smooth. vol+: tap tempo (3+
taps). Let go of Function to leave. Draws are kept in the app store after the tuning record
once the draw ends while stopped (or at exit), tied to the set record they were made on;
writing the tuning record from the installer clears them.

## how it is built

- `engine/`: the engine, plain C with no Zephyr (`engine.h` lists its port): beat clock and
  snap, song timelines, 8 voices (4 with a 28-block cache, 4 with 20), the transitions, the
  effects (`fx.c`: the DSP and the split; `chord.c`: chord theory and sounds; `engine.c`: instances, chains, admission against
  one cost table (`eng_cycles`), macros, chance, beat repeat), an
  earliest-deadline read scheduler with one
  read of up to 8 blocks in flight, read admission against the measured card rate, the
  controls and the LEDs. Inputs are events applied at a 2 ms block start, so the same events
  give the same samples on every target. `engine/tests/run.sh` runs its host tests.
- `src/main.c`: the device side. Audio (main thread, I2S to the codecs, or the sim's audio
  sink), the eMMC thread (answers the engine's reads), the control scan on the system
  workqueue (every 8 ms: both key ladders, decoded with the record's levels; the faders, not
  read while a ladder key is down plus 24 ms; the LEDs). rwd or fwd alone is the exception:
  it sags the fader rail by a known gain, undone with the model of `apps/wakes`.
  `rocker_faders` 0 (or `CONFIG_SP1LL_ROCKER_FADERS=n`) freezes the faders under the rocker
  too, if a device shows a larger error (mix-in then has swaps, take all and the roll).
- `render/`: the jam renderer: the engine re-performs a jam from a card image (`cli.c`), or
  in the studio from blocks read over USB (`render.wasm`, freestanding wasm32, same code).
- `engine/tune.c`: the tuning record, its sanity rules and the ladder decoder (host-tested).
  Watchdog channels: audio 0.5 s, control 1 s, eMMC 2 s.
- `src/codecs.c`: the codec setup of `apps/sp66` (MIT, see `NOTICE`).
- `CONFIG_SP1LL_SPEED_PCT` (bench only): every slot at 50-200 % speed.
