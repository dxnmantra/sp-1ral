# Device safety: hard rules

Every firmware and tool in this repo follows these. Breaking one can brick a unit.

- **Never** write flash below `0x20000`. That is the TE bootloader, and there is no reset pin.
  Overwriting it means opening the case and using SWD.
- **Never** write `GPREGRET`. The TE bootloader uses it to choose between firmware flash and
  album upload. Handoff uses GPREGRET2 (primary); the RAM block is best-effort.
- Never write page 0xFF000. The app slot ends at 0xFD000.
- Every firmware must: feed the WDT (the bootloader starts a ~5 s one), turn faults into a
  reboot, power down to SYSTEM_OFF, clear RESETREAS, and keep the Track1+4 recovery working.
- Feed the WDT only while the device can still be recovered: gated on the threads that run
  the way out (keys, power-off, exit), never from an ungated ISR or timer. An ungated feed
  turns any hang into a device that only a battery disconnect resets. SDK apps get this from
  the safety kit (`sdk/README.md`); don't add your own feed around it.
- Keep an ISR-level way out: in SDK apps, holding Function until the device restarts (up to
  ~13 s by default) restarts the app, even a frozen one, into the launcher (the kit stops
  feeding after `CONFIG_SPRL_DEADMAN_MS` held, 8 s by default; the WDT resets within ~5 s; the
  launcher opens its safe menu on a WDT reset). Only an app with the vol+ & vol- restart
  (`CONFIG_SPRL_RESTART_KEY`) may lengthen the dead-man, and to at most 60 s. Keep the
  button rail P1.10 driven: the kit ignores Function while it is off.
- The dead-man is "Function held with no other key press". An app that plays with Function
  held (a layer) may call `sprl_deadman_defer()` for each key-down edge of another key
  (Track, Play, rocker, vol) it sees while Function is down; each call restarts the
  `CONFIG_SPRL_DEADMAN_MS` count. Never call it for a fader, from a timer, or for a key that
  is merely still held. The counts stay in the timer ISR, and one continuous Function hold
  resets after `CONFIG_SPRL_DEADMAN_MAX_MS` (120 s by default and at most) however often it
  was deferred; only Function up restarts that count. An app that never calls it keeps the
  plain hold. Why a hung app still gets out:
  - every thread stuck: nothing defers, reset after `CONFIG_SPRL_DEADMAN_MS` as before;
  - the thread that reads the keys runs but the app is broken: only a new key press defers,
    so Function held with nothing else touched resets after `CONFIG_SPRL_DEADMAN_MS`;
  - a stuck key or a noisy ladder making presses, or an app that defers in a loop by mistake:
    the kit takes one restart per 500 ms tick, drops calls from an ISR, and resets at the cap;
  - interrupts locked: the timer does not run, so nothing feeds (as before).
- Don't re-initialize what the bootloader already started (LFCLK/HFCLK, PWM2/3, SAADC) unless
  it has been verified on hardware.
- Flashing wipes the stock TE firmware for good. Say so before suggesting a flash.
- No shell command that writes arbitrary memory or flash: `CONFIG_DEVMEM_SHELL` and
  `CONFIG_FLASH_SHELL` are off on `sp1` and the build fails if an app enables them.
- Board `sp1` has no SWD flash runners (nrfjprog/jlink/nrfutil can erase the bootloader).

## Accuracy

- Before stating any byte, pin, opcode or speed, check the reference library's
  `hallucination-watchlist.md` and `corrections.md` (`ref/sp-1/`, cloned by `scripts/setup.sh`).
  Some of its FAQ files are stale; `corrections.md` wins.
- Cite as `[file:path]`, `[ref: references/NN-*.md]`, or `[Discord #ch, author, date]`. No
  source found: say so instead of guessing.
- TimK (tkt1000) ≠ ericlewis. Name which firmware you mean (stock TE / sp1-midi / looper / ...).
- Write down every hardware result (entry format: `apps/spike/LOG-TEMPLATE.md`).
