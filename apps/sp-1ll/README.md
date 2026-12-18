# sp-1ll

A 4-stem song player for the SP-1. Phase 2: playback. It plays the first song in the
eMMC song catalog (put there by the installer or `tools/sprl_song.py`): four slots stream
the song's IMA-ADPCM stems over the SDK's SPIM3 read path, mixed by the faders, with cuts,
a beat-synced master loop and per-slot reverse / half speed.

**Status: never run on hardware.** Checked in host tests, on `native_sim` and in the Renode
gate only. Read only: the write path is not built (`CONFIG_SPRL_EMMC_WRITE=n`) and every
read is checked to lie inside the chosen song.

```sh
sprl build -p always -b sp1 -d build/sp-1ll sp-1ral/apps/sp-1ll
tools/sprl_pack.py pack build/sp-1ll/zephyr/zephyr.bin -o sp-1ll.sprl --name sp-1ll --version 0.1.0 --icon 0b11000011
# sim: a song in <dir>/emmc.img, the output in <dir>/audio.wav
sprl build -p always -b native_sim/native/64 -S sp1-sim -S sp1ll-sim -d build/sim-sp-1ll sp-1ral/apps/sp-1ll
tools/sprl_song.py pack drums.wav bass.wav other.wav vocals.wav -o song.sp1l --bpm 120
tools/sprl_song.py sim-put song.sp1l --sim-dir <dir>
build/sim-sp-1ll/zephyr/zephyr.exe --sprl-dir=<dir> --sprl-audio=wav
```

## way out

- **Track 1 + Track 4** held 1.2 s, then released, while stopped: back to the launcher menu.
  While playing it does nothing (it would cut slots 1 and 4): stop first.
- **Function + Play** held 1 s: stop.
- **Function** alone held 3 s while stopped, then 1 s more (the LEDs sweep down; let go to
  cancel): power off.
- **vol+ & vol-** held 2 s: restart the app. Not on a device yet: the board does not know
  the pair's ladder level until it is measured (the sim and the emulator use a stand-in).
- **Function** held about 35 s (the app hung): the watchdog resets into the launcher's menu.
  The dead-man is 30 s here (`CONFIG_SPRL_DEADMAN_MS`), not 8 s, because Function is a shift.

## controls

| | stopped | playing |
|---|---|---|
| faders | slot volume (absolute) | slot volume |
| track tap | cut on / off | cut on / off (latched) |
| track hold | momentary cut | momentary cut; 3 tracks held: solo the 4th |
| track held + vol+ / vol- | reverse / half speed, applied when the track is let go | same |
| play | start | loop 1 beat from the press (snapped to 1/16); tap latches, hold is momentary, play again releases |
| play held + vol+ / vol- | | loop length x2 / /2 (1/32 beat .. 4 bars) |
| play held + rocker | | move the loop back / forward by its length |
| vol+ / vol- | master volume (16 steps, repeats when held) | same |
| function + play 1 s | | stop |

After Function (or the rocker) the faders hold their values until moved; a move then glides to
the fader, landing on the next 1/16 of the beat at least 30 ms later. The song's end stops and
rewinds. A read the card can't keep up with fades the slot out and back in, in time.

## how it is built

- `engine/`: the engine, plain C with no Zephyr (`engine.h` lists its port): beat clock and
  snap, 4 voices with a 28-block cache each, an earliest-deadline read scheduler with one
  read of up to 8 blocks in flight, read admission against the measured card rate, the
  controls and the LEDs. Inputs are events applied at a 2 ms block start, so the same events
  give the same samples on every target. `engine/tests/run.sh` runs its host tests.
- `src/main.c`: the device side. Audio (main thread, I2S to the codecs, or the sim's audio
  sink), the eMMC thread (answers the engine's reads), the control scan on the system
  workqueue (faders every 8 ms, no fader reads while a ladder key is down plus 24 ms, LEDs).
  Watchdog channels: audio 0.5 s, control 1 s, eMMC 2 s.
- `src/codecs.c`: the codec setup of `apps/sp66` (MIT, see `NOTICE`).
- `CONFIG_SP1LL_SPEED_PCT` (bench only): every slot at 50-200 % speed.
