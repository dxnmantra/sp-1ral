#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# sp1-sim checks: build the template, the test app and sp-1ll for native_sim/native/64 -S sp1-sim,
# then run tests/sim/test_sim.py. Headless; touches no device.
#   SPRL_SIM_BUILD  build dir prefix (default <workspace>/build/sim -> build/sim-template,
#                   build/sim-test)
set -e
here=$(cd "$(dirname "$0")" && pwd)
ws=$(cd "$here/../../.." && pwd)
export SPRL_SIM_BUILD="${SPRL_SIM_BUILD:-$ws/build/sim}"
cd "$ws"
[ -n "$VIRTUAL_ENV" ] || . "$ws/.venv/bin/activate"
sprl build -p always -b native_sim/native/64 -S sp1-sim -d "$SPRL_SIM_BUILD-template" sp-1ral/apps/template
sprl build -p always -b native_sim/native/64 -S sp1-sim -S sim-test-keys -d "$SPRL_SIM_BUILD-test" sp-1ral/tests/sim/app
# + the restart gesture (stand-in vol pair level) and the 30 s dead-man
sprl build -p always -b native_sim/native/64 -S sp1-sim -S sim-test-keys -S sprl-volpair-test \
	-S sim-test-restart -d "$SPRL_SIM_BUILD-test-rk" sp-1ral/tests/sim/app
# sp-1ll (+ the stand-in vol pair level, so the restart can be pressed)
sprl build -p always -b native_sim/native/64 -S sp1-sim -S sp1ll-sim -S sprl-volpair-test \
	-d "$SPRL_SIM_BUILD-sp-1ll" sp-1ral/apps/sp-1ll
python3 -m unittest discover -v -s "$here" -p 'test_*.py'
