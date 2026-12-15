#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Engine checks (WP5, WP6): build apps/engine for sp1 (size check only) and for
# native_sim/native/64 -S sp1-sim, then run tests/sim/test_engine.py and the mod traces. Headless; touches no
# device. Needs the Lua checkout (sprl update lua).
#   SPRL_SIM_BUILD  build dir prefix (default <workspace>/build/sim -> build/sim-engine,
#                   build/sim-engine-sp1)
set -e
here=$(cd "$(dirname "$0")" && pwd)
ws=$(cd "$here/../../.." && pwd)
export SPRL_SIM_BUILD="${SPRL_SIM_BUILD:-$ws/build/sim}"
cd "$ws"
[ -n "$VIRTUAL_ENV" ] || . "$ws/.venv/bin/activate"
sprl build -p always -b sp1 -d "$SPRL_SIM_BUILD-engine-sp1" sp-1ral/apps/engine
sprl build -p always -b native_sim/native/64 -S sp1-sim -d "$SPRL_SIM_BUILD-engine" sp-1ral/apps/engine
python3 -m unittest discover -v -s "$here" -p test_engine.py
# Example mod traces and the mod editors' exports in the engine (WP6, D-041; needs node).
python3 -m unittest discover -v -s "$here/traces/mods"
