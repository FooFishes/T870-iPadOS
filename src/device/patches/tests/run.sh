#!/usr/bin/env bash
# 从补丁里取出加进内核的函数，在电脑上检查
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
sed -n '/^+\/\* The first hole that ends above pa/,/^ #define ROUND_L1/p' ../xnu/memory-holes.patch | sed -n 's/^+//p' > "$OUT/memory-holes.inc"
${CC:-gcc} -std=gnu11 -Wall -Wextra -Werror -Wno-sign-compare -fsanitize=address,undefined -I"$OUT" memory_holes_test.c -o "$OUT/test"
"$OUT/test"
