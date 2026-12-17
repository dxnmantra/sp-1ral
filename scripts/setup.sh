#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# One-time dev setup: Python venv + sprl workspace + Zephyr SDK (ARM only).
# No sudo. Workspace = parent dir of this repo. Re-runnable.
set -euo pipefail

SDK_VER=1.0.1
SDK_DIR="${ZEPHYR_SDK_INSTALL_DIR:-$HOME/zephyr-sdk-$SDK_VER}"
SDK_URL="https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v$SDK_VER"
# Reference library pinned so the JS cross-check (tools/tests) doesn't move with upstream.
REF_URL=https://github.com/marcabisamra/SP-1-knowledgebase-skill
REF_REV=a32d36f026ec590c7505d9d889e197e4994495e4
# --emu: Renode for the full-chip emulator (emu/). Linux x86_64 portable build.
RENODE_VERSION=1.17.1
RENODE_URL=https://github.com/renode/renode/releases/download/v${RENODE_VERSION}/renode-${RENODE_VERSION}.linux-portable.tar.gz
RENODE_SHA256=ac94177678f0ad8f76f0a95bb1b8ad666b448d9a71545b1a06c80b3a847f8d9c
EMU=0
case "${1:-}" in
  "") ;;
  --emu)
    EMU=1
    [ "$(uname -m)" = x86_64 ] || { echo "error: --emu: the pinned Renode build is x86_64 only" >&2; exit 1; } ;;
  *) echo "usage: $0 [--emu]" >&2; exit 2 ;;
esac

# Prerequisites up front (the SDK's own setup.sh needs wget; tar -xJ needs xz).
missing=""
for c in git cmake ninja uv curl wget xz; do
  command -v "$c" >/dev/null || missing="$missing $c"
done
if [ -n "$missing" ]; then
  echo "error: missing:$missing" >&2
  echo "  Debian/Ubuntu: sudo apt-get install git cmake ninja-build curl wget xz-utils" >&2
  echo "  uv: https://docs.astral.sh/uv/getting-started/installation/" >&2
  exit 1
fi

REPO="$(cd "$(dirname "$0")/.." && pwd)"
TOP="$(dirname "$REPO")"
cd "$TOP"

# Zephyr's pip deps lag new Pythons; pin 3.12.
[ -d .venv ] || uv venv --python 3.12 .venv
source .venv/bin/activate
uv pip install -q west jsonschema   # jsonschema: `sprl update` applies zephyr/patches.yml
ln -sf "$REPO/scripts/sprl" .venv/bin/sprl

[ -d .west ] || sprl init -l --mf sprl.yaml "$(basename "$REPO")"
manifest="$(sprl config manifest.path)"
if [ "$manifest" != "$(basename "$REPO")" ]; then
  echo "error: $TOP/.west belongs to manifest '$manifest', not '$(basename "$REPO")'." >&2
  echo "  Use a fresh workspace dir, or remove $TOP/.west if it's stale." >&2
  exit 1
fi
sprl config manifest.file sprl.yaml   # also migrates a workspace made with the old manifest name
sprl update --narrow -o=--depth=1
uv pip install -q -r zephyr/scripts/requirements-base.txt
sprl zephyr-export

if [ ! -x "$SDK_DIR/setup.sh" ]; then
  if [ -e "$SDK_DIR" ]; then
    echo "error: $SDK_DIR exists but has no setup.sh (partial download?). Remove it and re-run." >&2
    exit 1
  fi
  tmp="$(mktemp -d)"
  curl -fsSL "$SDK_URL/zephyr-sdk-${SDK_VER}_linux-x86_64_minimal.tar.xz" | tar -xJ -C "$tmp"
  mv "$tmp/zephyr-sdk-$SDK_VER" "$SDK_DIR"
  rmdir "$tmp"
fi
# arm toolchain + host tools (dtc etc.) + cmake package registration
(cd "$SDK_DIR" && ./setup.sh -t arm-zephyr-eabi -h -c)

# Reference library (gitignored). Third-party docs + the solderless JS that tools/tests
# compares te_flash.py against. Not vendored: its license is unknown.
REF="$REPO/ref/sp-1"
if [ -z "${SKIP_REF:-}" ] && [ ! -e "$REF" ]; then
  git init -q "$REF"
  git -C "$REF" fetch -q --depth 1 "$REF_URL" "$REF_REV"
  git -C "$REF" checkout -q FETCH_HEAD
fi

RENODE_DIR="$TOP/tools/renode"
if [ "$EMU" = 1 ] && [ ! -x "$RENODE_DIR/renode_${RENODE_VERSION}-portable/renode" ]; then
  tgz="$RENODE_DIR/renode-${RENODE_VERSION}.linux-portable.tar.gz"
  mkdir -p "$RENODE_DIR"
  curl -fsSL -o "$tgz" "$RENODE_URL"
  echo "$RENODE_SHA256  $tgz" | sha256sum -c --quiet -
  tar xzf "$tgz" -C "$RENODE_DIR"
  rm "$tgz"
fi

echo "OK: source $TOP/.venv/bin/activate"
