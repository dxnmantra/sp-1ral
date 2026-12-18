# Third-party code in sdk/

## ericlewis/sp1-midi

- Upstream: https://github.com/ericlewis/sp1-midi
- Commit: `43f5eae90d999a7defd9a20d06cd1bf4612fa235`
- License: the repo says MIT (`LICENSE`, "Copyright (c) 2026 Eric Lewis"; text below). Some
  copied files also carry an upstream `SPDX-License-Identifier: Apache-2.0` line, kept as is
  (the driver `.c` files, the bindings, `Kconfig.sp1`, `Kconfig.defconfig`, `sp1_defconfig`,
  `sp1.yaml`). Both are compatible with distributing sp-1ral under Apache-2.0; the MIT
  notice below must stay with the copies. The `apps/midi` files had no SPDX upstream and carry
  `MIT` (the repo license) plus this attribution.
- **No SPDX line** (none upstream, none invented here): `boards/teenageengineering/sp1/sp1.dts`,
  `sp1-pinctrl.dtsi`, `board.cmake`, `board.yml`, `drivers/audio/cs42l42_codec.h`,
  `drivers/audio/tas2505_codec.h`, `drivers/charger/charger_bq24232.h` and `drivers/Kconfig`.
  These come from the MIT-licensed sp1-midi repo at the commit above and are under its MIT
  license (notice below), with the sp-1ral changes listed in the table.
- No longer fetched by `sprl.yaml`; this commit is the provenance pin.

| sp-1ral file | upstream file | changes |
|---|---|---|
| `drivers/audio/cs42l42_codec.[ch]` | `drivers/audio/cs42l42_codec.[ch]` | `DEVICE_API(audio_codec, ...)` instead of the deprecated `struct audio_codec_api`; `__maybe_unused` on `cs42l42_update_reg` |
| `drivers/audio/tas2505_codec.[ch]` | `drivers/audio/tas2505_codec.[ch]` | `DEVICE_API(audio_codec, ...)` |
| `drivers/charger/charger_bq24232.[ch]` | `drivers/charger/charger_bq24232.[ch]` | none |
| `drivers/Kconfig` | `drivers/audio/Kconfig`, `drivers/charger/Kconfig` | merged; `DT_HAS_*` dependencies + selects added |
| `boards/teenageengineering/sp1/dts/bindings/**` | `dts/bindings/**` (cs42l42, tas2505, bq24232, stem-emmc) | none |
| `dts/bindings/vendor-prefixes.txt` | `dts/bindings/vendor-prefixes.txt` | none |
| `boards/teenageengineering/sp1/*` | `boards/teenageengineering/stem_player/*` | renamed to `sp1`; changes marked `sp-1ral:` in `sp1.dts`; `CONFIG_CLOCK_CONTROL_NRF_K32SRC_SYNTH` dropped |
| `snippets/sp1-sim/sp1-sim.overlay` (values only) | `boards/teenageengineering/stem_player/stem_player.dts` | new file; pin numbers, ADC ladder thresholds and ADC channel settings taken from it, under the MIT notice below |

`apps/midi/` (outside sdk/) is a port of sp1-midi's `app/` at the same commit; see `apps/midi/README.md`.

The sp1-midi sources that fail on Zephyr 4.5 (`nrf.h` not found) are `subsys/` C++
(`Watchdog.cpp` etc.), not copied. The three drivers built on 4.5 after the changes above.

```
MIT License

Copyright (c) 2026 Eric Lewis

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## chattock/sp1-tape-looper + timknapen/SP-1-dev (SPIM3 eMMC data path)

- Upstream: https://github.com/chattock/sp1-tape-looper, file `firmware/src/sp1_emmc.c`
- Commit: `5c5835d5e4713868b02de918d0de5885c80d3d0e`
- License: MIT ("Copyright (c) 2026 chattock"); its eMMC protocol logic comes from
  https://github.com/timknapen/SP-1-dev (MIT, "Copyright (c) 2026 Tim Knapen"). Both notices below.
- Ported, not copied: the SPIM3 data-block transfer (`spim_xfer`, the 514-byte RX and the
  0xFF/0xFE-framed TX), CMD23 + CMD18 multi-block reads and CMD25 + CMD12 multi-block writes,
  rewritten in `lib/sprl/emmc.c` (`CONFIG_SPRL_EMMC_SPIM`) around the existing bit-banged
  command path. Changes: wall-clock bounds and watchdog feeding, the last try of every block
  bit-banged, a failed burst finished block by block, no HPI, cache or async paths (the
  header comment of `emmc.c` lists them).

```
MIT License

Copyright (c) 2026 chattock

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

```
MIT License

Copyright (c) 2026 Tim Knapen

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## dustMason/sp-66 (used by `apps/sp66`, outside sdk/)

- Upstream: https://github.com/dustMason/sp-66
- Commit: `54555f7b69ecd494d042d069b2074f425c21cad6` (2026-12-12; upstream has no tags).
- License: MIT (`LICENSE`, "Copyright (c) 2026 Jordan Sitkin"; text below, and copied as
  `apps/sp66/LICENSE`). Upstream's `firmware/NOTICE` and `firmware/licenses/` (the MIT notices
  of Wakes, sp1-tape-looper, SP-1-dev, sp1-midi and feldd, whose material it adapts) are copied
  unchanged to `apps/sp66/NOTICE` and `apps/sp66/licenses/`.
- Copied into this repo: `firmware/src/` -> `apps/sp66/src/`, `src/` -> `apps/sp66/core/`,
  `tools/ds64_bank*.c` -> `apps/sp66/tools/`, plus `CMakeLists.txt`, `prj.conf` and
  `app.overlay` adapted. Changes are marked `sp-1ral:` and listed in `apps/sp66/README.md`;
  `core/` and `tools/` are unchanged. Upstream's files had no SPDX line except
  `usb_midi.c` (`MIT`); the changed files now carry `MIT` plus this attribution.
- `apps/sp-1ll/src/codecs.c` and `codecs.h` are copies of `apps/sp66/src/codecs.*` (MIT, same
  attribution; notices in `apps/sp-1ll/NOTICE` and `apps/sp-1ll/licenses/`).

```
MIT License

Copyright (c) 2026 Jordan Sitkin

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## Worldwave/Wakes (used by `apps/wakes`, outside sdk/)

- Upstream: https://github.com/Worldwave/Wakes
- Commit: `4956b79cc4465cc6a5e88346c35d03ea69e3f333` (2026-10-30; release v0.9.0 plus a README
  update).
- License: MIT (`LICENSE`, "Copyright (c) 2026 Adara Barami | Worldwave"; text below, and copied
  as `apps/wakes/LICENSE`). Upstream's `NOTICE` and `LICENSES/` (Mutable Instruments, feldd,
  sp1-tape-looper, SP-1-dev, sp1-midi, FatFs, Apache-2.0) are copied unchanged. Its vendored
  `third_party/eurorack/` (Plaits, Marbles, stmlib; MIT, Emilie Gillet) and `third_party/feldd/`
  (MIT) are copied with their READMEs.
- Copied into this repo: `firmware/src/` (without the eMMC, storage, STANDBY and USB audio
  files) -> `apps/wakes/src/`, `config/`, `tools/gen_*.py`, `tools/apply_patch.py`,
  `third_party/eurorack/`, `third_party/feldd/`, plus `firmware/CMakeLists.txt`, `Kconfig`,
  `prj.conf`, `app.overlay` and `VERSION`. Changes are marked `sp-1ral:` and listed in
  `apps/wakes/README.md`; the changed files carry `MIT` plus this attribution.

```
MIT License

Copyright (c) 2026 Adara Barami | Worldwave

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## Lua 5.4 (used by `apps/engine`, outside sdk/)

- Upstream: https://github.com/lua/lua (the official mirror), tag `v5.4.9`, commit
  `312b9efaa1061c2c4cad08554dbc1351c3270eef`. Fetched by `sprl.yaml` (project `lua`,
  `modules/lib/lua` in the workspace) with `sprl update lua`; nothing is copied into this repo.
- License: MIT (notice below, from the end of `lua.h`).
- Use: `apps/engine/CMakeLists.txt` compiles the core plus `lbaselib`, `lstrlib`,
  `ltablib`, `lmathlib`, `lutf8lib` from a copy in the build dir, with two configure-time
  patches: `luaconf.h` (`LUA_32BITS 1`, `LUAI_MAXCCALLS 24`, `MAXCCALLS 64`, no stdio/locale, string-hash
  seed and sort pivot from `k_cycle_get_32()`; `math.randomseed()`'s default still calls
  `time()`) and `lstrlib.c` (`match()` calls `sprl_lua_match_step()`). Not built: `lua.c`,
  `liolib`, `loslib`, `loadlib`, `ldblib`, `lcorolib`, `linit`, `ltests`.
- Known Lua 5.4 CVEs (CVE-2022-28805, CVE-2022-33099, CVE-2021-43519): UNVERIFIED
  whether 5.4.9 fixes each; they were reported against older 5.4 releases (5.4.4 or earlier),
  but no fix commit was checked here. 5.4.9 is the newest 5.4 tag on 2026-12-15.

```
Copyright (C) 1994-2026 Lua.org, PUC-Rio.

Permission is hereby granted, free of charge, to any person obtaining
a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice shall be
included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```
