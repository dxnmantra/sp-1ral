#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# WP3 gate (D-038): stub + Renode (headless) + batch GDB. Exit = GDB's exit status.
# Usage: emu/gate.sh [build dir with zephyr/zephyr.{bin,elf}]   (default $WS/build/wp3-launcher)
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
WS=$(cd "$REPO/.." && pwd)
SDK=${ZEPHYR_SDK_INSTALL_DIR:-$HOME/zephyr-sdk-1.0.1}
RENODE=${RENODE:-$WS/tools/renode/renode_1.17.1-portable/renode}
GDB=$SDK/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-gdb
B=${1:-$WS/build/wp3-launcher}/zephyr
E=$WS/build/wp3-emu
mkdir -p "$E"
cd "$REPO"

python3 emu/mkstub.py "$B/zephyr.bin" "$E/stub.bin"
setsid "$RENODE" --disable-gui --plain -P -1 \
	-e "\$elf=@$B/zephyr.elf; \$stub=@$E/stub.bin; include @emu/sp1.resc" >"$E/renode.log" 2>&1 &
RP=$!
# Renode's launcher script starts the .NET runtime as a child: kill the whole group.
trap 'kill -- -$RP 2>/dev/null || true; wait $RP 2>/dev/null || true' EXIT

for _ in $(seq 60); do
	(exec 3<>/dev/tcp/127.0.0.1/3333) 2>/dev/null && break
	kill -0 $RP 2>/dev/null || { echo "renode exited, see $E/renode.log" >&2; exit 1; }
	sleep 1
done
rc=0
timeout 120 "$GDB" -batch -x emu/gate.gdb "$B/zephyr.elf" >"$E/gdb.log" 2>&1 || rc=$?
grep -E '^Breakpoint [0-9]+, ' "$E/gdb.log" || true
echo "PWM2/PWM3 accesses: $(grep -c 'non existing peripheral at 0x4002[2D]' "$E/renode.log" || true)"
exit $rc
