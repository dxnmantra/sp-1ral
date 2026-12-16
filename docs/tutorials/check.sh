#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Runs docs/tutorials/first-app.md, first-mod.md and agent.md verbatim (CI: the engine step): every line of
# every ```sh block in order (from the workspace root), and writes every file block (```lang PATH).
# Long-running commands (sprl run, the static server) run in the background until their expected
# output shows, then are stopped by process group. `sprl install` and `sprl agent call` run with
# a Python audit hook that refuses and records any open of a serial device: no device, ever.
# Headless; touches no device; opens no browser. Removes what it created.
#   bash sp-1ral/docs/tutorials/check.sh
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
ws=$(cd "$here/../../.." && pwd)
cd "$ws"
tmp=$(mktemp -d)
created=()
bg=""

fail() { echo "FAIL: $*" >&2; exit 1; }
cleanup() {
  [ -n "$bg" ] && kill -KILL -- "-$bg" 2>/dev/null || true
  for p in "${created[@]}"; do rm -rf "$p"; done
  rm -rf "$tmp"
}
trap cleanup EXIT

# Everything the tutorials create; none may exist (nothing of yours is reused or overwritten).
for p in sp-1ral/apps/hello my-mods build/hello build/hello-sim build/engine-sim build/agent-tutorial; do
  [ ! -e "$p" ] || fail "$p exists; move it away first (this check creates and removes it)"
  created+=("$p")
done

# Audit hook for `sprl install`: any open of a serial-looking device is refused and logged.
cat > "$tmp/sitecustomize.py" <<'EOF'
import os, sys
def _hook(ev, args):
    if ev == "open" and isinstance(args[0], (str, bytes)):
        p = os.fsdecode(args[0])
        if p.startswith(("/dev/tty", "/dev/serial", "/dev/cu.", "/dev/rfcomm")):
            with open(os.environ["SPRL_TUTORIAL_OPENED"], "a") as f:
                f.write(p + "\n")
            raise PermissionError("tutorial check: no device access")
sys.addaudithook(_hook)
EOF

# Background command: run until the probe command ($2) succeeds (or 900 s), then stop it.
background() {
  local line=$1 probe=$2 log=$tmp/bg.log
  setsid bash -c "$line" > "$log" 2>&1 &
  bg=$!
  for _ in $(seq 1800); do
    eval "$probe" && break
    kill -0 "$bg" 2>/dev/null || { cat "$log" >&2; fail "'$line' exited before: $probe"; }
    sleep 0.5
  done
  eval "$probe" || { tail -20 "$log" >&2; fail "'$line': '$probe' not true in 900 s"; }
  kill -TERM -- "-$bg" 2>/dev/null || true
  for _ in $(seq 40); do kill -0 "$bg" 2>/dev/null || break; sleep 0.25; done
  kill -0 "$bg" 2>/dev/null && fail "'$line' did not stop on SIGTERM"
  bg=""
  head -5 "$log"
  cp "$log" "$tmp/last.log"
}
has() { grep -qE "$1" "$tmp/bg.log"; }
served() {   # GET from the local static server; true if 200 and the body has $2
  python3 -c 'import sys, urllib.request as u
sys.exit(0 if sys.argv[2].encode() in u.urlopen(sys.argv[1], timeout=2).read() else 1)' "$1" "$2" 2>/dev/null
}

check_line() {
  local line=$1
  echo "\$ $line"
  case "$line" in
    "source "*) set +u; eval "$line"; set -u ;;
    "sprl mod check "*)
      eval "$line" > "$tmp/out.log" 2>&1 || { cat "$tmp/out.log" >&2; fail "'$line'"; }
      grep -q "^OK$" "$tmp/out.log" || fail "sprl mod check did not say OK"
      ;;
    "python3 -m http.server"*)
      background "$line" 'served http://127.0.0.1:8000/editors/ "Mod editors"'
      
      ;;
    *"sprl run sp-1ral/apps/hello"*)
      background "$line" 'has "\"led\": \"play_1\", \"pulse\": [1-9]"'
      ;;
    *"sprl run sp-1ral/apps/engine"*)
      background "$line" 'has "\"led\": \"play_2\", \"pulse\": [1-9]" && served http://127.0.0.1:8765/editors/ "Mod editors" && served http://127.0.0.1:8765/catalog/ "Mod library"'
      grep -q '"led": "play_1", "pulse": [1-9]' "$tmp/last.log" || fail "glow: no play_1 frame"
      grep -q "mod: glow started" my-mods/sim/sim.log || fail "glow: no log line"
      ! grep -q "stopped:" my-mods/sim/sim.log || fail "glow: the mod was stopped"
      [ ! -e my-mods/sim/run.json ] || fail "run.json left behind"
      ;;
    "sprl install "*)
      SPRL_TUTORIAL_OPENED=$tmp/opened PYTHONPATH="$tmp${PYTHONPATH:+:$PYTHONPATH}" \
        bash -c "$line" > "$tmp/install.log" 2>&1 || { cat "$tmp/install.log" >&2; fail "install"; }
      grep -q "^dry run: would write .*hello.sprl (hello 0.1, " "$tmp/install.log" || fail "no dry-run line"
      grep -q "Nothing was sent to any device" "$tmp/install.log" || fail "no 'nothing sent' line"
      [ ! -e "$tmp/opened" ] || fail "a serial device was opened: $(cat "$tmp/opened")"
      ;;
    "sprl agent call "*)
      SPRL_TUTORIAL_OPENED=$tmp/opened PYTHONPATH="$tmp${PYTHONPATH:+:$PYTHONPATH}" \
        bash -c "$line" > "$tmp/agent.log" 2> "$tmp/agent.err" || { cat "$tmp/agent.log" "$tmp/agent.err" >&2; fail "'$line'"; }
      head -40 "$tmp/agent.log"
      [ ! -e "$tmp/opened" ] || fail "a serial device was opened: $(cat "$tmp/opened")"
      want() { grep -qF -- "$1" "$tmp/agent.log" || { cat "$tmp/agent.err" >&2; fail "'$line': no $1"; }; }
      case "$line" in
        *sprl.device.flash*) want '"decision": "denied"'; want "refused, as expected" ;;
        *"--allow device-write"*) want '"decision": "flag"'; want '"dry_run": false' ;;
        *sprl.install*) want '"dry_run": true'; want '"occupied": false' ;;
        *sprl.job.events*) want '"key": "track_1"'; want '"led": "play_1"' ;;
      esac
      ;;
    *) eval "$line" > "$tmp/out.log" 2>&1 || { cat "$tmp/out.log" >&2; fail "'$line'"; }
      cat "$tmp/out.log"
      ;;
  esac
}

run_tutorial() {
  local md=$here/$1 fence="" path="" body=""
  echo "== $1"
  while IFS= read -r l; do
    if [ -z "$fence" ]; then
      case "$l" in
        '```sh') fence=sh ;;
        '```'*' '*) fence=file; path=${l#* }; body="" ;;
        '```'*) fence=other ;;
      esac
      continue
    fi
    if [ "$l" = '```' ]; then
      [ "$fence" = file ] && { mkdir -p "$(dirname "$path")"; printf '%s' "$body" > "$path"; echo "(wrote $path)"; }
      fence=""
      continue
    fi
    case "$fence" in
      sh) [ -n "$l" ] && check_line "$l" ;;
      file) body+="$l"$'\n' ;;
    esac
  done < "$md"
}

run_tutorial first-app.md
[ -f sp-1ral/apps/hello/src/main.c ] || fail "sprl new made no app"
run_tutorial first-mod.md
cmp -s my-mods/glow/leds.lua sp-1ral/tools/web/test/editors/leds.lua || fail "export differs from the editor golden file"
run_tutorial agent.md
[ ! -e build/agent-tutorial ] || fail "agent.md left build/agent-tutorial behind"
echo "PASS: all three tutorials ran verbatim (installs stayed on the dry run or the fake library, no device opened)"
