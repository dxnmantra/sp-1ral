#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Host tests for the installer core (protocol, write guard, COMMIT order) + the stdin/stdout
# harness that tools/sprl_install.py --dry-run drives. Needs only a C compiler.
#   run.sh             build + run the C tests (in a private mktemp -d dir, removed after)
#   run.sh --host DIR  build the harness into DIR (the caller's private dir), print its path
set -e
here=$(cd "$(dirname "$0")" && pwd)
flags="-std=c11 -Wall -Wextra -Werror -O1 -I$here/../../../launcher/tests/shim \
	-I$here/../../../sdk/include -I$here/../src -I$here/../../../launcher/src"
srcs="$here/../src/inst.c $here/../../../launcher/src/core.c"
if [ "$1" = "--host" ]; then
	[ -d "$2" ] || { echo "usage: run.sh --host DIR" >&2; exit 2; }
	# shellcheck disable=SC2086
	cc $flags "$here/host.c" $srcs -o "$2/host"
	echo "$2/host"
	exit 0
fi
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
# shellcheck disable=SC2086
cc $flags "$here/host.c" $srcs -o "$out/host"
# shellcheck disable=SC2086
cc $flags -fsanitize=address,undefined "$here/test_inst.c" $srcs -o "$out/test"
"$out/test"
