#!/bin/bash
# Quick local syntax check of a self-contained GINKGO driver before a 15-minute CI build.
# usage: syncheck.sh bsd/dev/ginkgo_touch.c   (path relative to ~/ginkgo-ios/xnu-work)
set -euo pipefail
f=$HOME/ginkgo-ios/xnu-work/$1
t=$(mktemp --suffix=.c)
sed -e '/^#include/d' "$f" > "$t"
clang -fsyntax-only -Wall -Wextra -Wno-unused-parameter -DARM64_BOARD_CONFIG_GINKGO \
	-include "$HOME/ginkgo-ios/syncheck-stub.h" "$t"
rm -f "$t"
echo "syntax OK: $1"
