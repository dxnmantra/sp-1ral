# Device safety: hard rules

Every firmware and tool in this repo follows these. Breaking one can brick a unit.

- **Never** write flash below `0x20000`. That is the TE bootloader, and there is no reset pin.
  Overwriting it means opening the case and using SWD.
- **Never** write `GPREGRET`. The TE bootloader uses it to choose between firmware flash and
  album upload. Handoff uses GPREGRET2 (primary, D-006); the RAM block is best-effort.
- Never write page 0xFF000 (D-007). The app slot ends at 0xFD000.
- Every firmware must: feed the WDT (the bootloader starts a ~5 s one), turn faults into a
  reboot, power down to SYSTEM_OFF, clear RESETREAS, and keep the Track1+4 recovery working.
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
- Hardware results go in `docs/HARDWARE-LOG.md`, decisions in `docs/DECISIONS.md` (append-only).
