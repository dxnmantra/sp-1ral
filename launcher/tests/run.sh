#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Host test for the launcher core. Needs only a C compiler.
#   run.sh [BUNDLE]   BUNDLE = a sprl_bundle.py output: also check that its app boots
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${TMPDIR:-/tmp}/sprl_launcher_test
cc -std=c11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
	-I"$here/shim" -I"$here/../../sdk/include" \
	"$here/test_core.c" "$here/../src/core.c" -o "$out"
"$out" "$@"
