# Third-party code in sdk/

## ericlewis/sp1-midi

- Upstream: https://github.com/ericlewis/sp1-midi
- Commit: `43f5eae90d999a7defd9a20d06cd1bf4612fa235`
- License: the repo says MIT (`LICENSE`, "Copyright (c) 2026 Eric Lewis"; text below). Some
  copied files also carry an upstream `SPDX-License-Identifier: Apache-2.0` line, kept as is
  (the driver `.c` files, the bindings, `Kconfig.sp1`, `Kconfig.defconfig`, `sp1_defconfig`,
  `sp1.yaml`). Both are compatible with distributing sp-1ral under Apache-2.0 (D-026); the MIT
  notice below must stay with the copies. The `apps/midi` files had no SPDX upstream and carry
  `MIT` (the repo licence) plus this attribution.
- **No SPDX line** (none upstream, none invented here; D-030): `boards/teenageengineering/sp1/sp1.dts`,
  `sp1-pinctrl.dtsi`, `board.cmake`, `board.yml`, `drivers/audio/cs42l42_codec.h`,
  `drivers/audio/tas2505_codec.h`, `drivers/charger/charger_bq24232.h` and `drivers/Kconfig`.
  These come from the MIT-licensed sp1-midi repo at the commit above and are under its MIT
  licence (notice below), with the sp-1ral changes listed in the table.
- No longer fetched by `sprl.yaml` (D-027); this commit is the provenance pin.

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

## Lua 5.4 (used by `apps/engine`, outside sdk/)

- Upstream: https://github.com/lua/lua (the official mirror), tag `v5.4.9`, commit
  `312b9efaa1061c2c4cad08554dbc1351c3270eef`. Fetched by `sprl.yaml` (project `lua`,
  `modules/lib/lua` in the workspace) with `sprl update lua`; nothing is copied into this repo.
- License: MIT (notice below, from the end of `lua.h`).
- Use (D-040): `apps/engine/CMakeLists.txt` compiles the core plus `lbaselib`, `lstrlib`,
  `ltablib`, `lmathlib`, `lutf8lib` from a copy in the build dir, with two configure-time
  patches: `luaconf.h` (`LUA_32BITS 1`, `LUAI_MAXCCALLS 24`, `MAXCCALLS 64`, no stdio/locale, string-hash
  seed and sort pivot from `k_cycle_get_32()`; `math.randomseed()`'s default still calls
  `time()`) and `lstrlib.c` (`match()` calls `sprl_lua_match_step()`). Not built: `lua.c`,
  `liolib`, `loslib`, `loadlib`, `ldblib`, `lcorolib`, `linit`, `ltests`.
- CVEs named in review DP-03 (CVE-2022-28805, CVE-2022-33099, CVE-2021-43519): UNVERIFIED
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
