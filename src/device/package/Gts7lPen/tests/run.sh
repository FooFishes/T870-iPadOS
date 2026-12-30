#!/usr/bin/env bash
# 在电脑上检查手写笔和保护壳的规则
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
gcc -Wall -Wextra -Werror -fsanitize=address,undefined -I.. pen_logic_test.c ../PenLogic.c -lm -o "$out/test"
"$out/test"
