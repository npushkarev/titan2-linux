#!/bin/sh
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=$(mktemp "${TMPDIR:-/tmp}/native-eint-test.XXXXXX")
trap 'rm -f "$out"' EXIT HUP INT TERM
${CC:-cc} -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -fno-omit-frame-pointer "$here/test_eint_map.c" -o "$out"
"$out"
