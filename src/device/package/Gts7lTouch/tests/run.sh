#!/usr/bin/env bash
# 在电脑上检查触摸数据和按键的规则
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
FLAGS=(-Wall -Wextra -Werror -fsanitize=address,undefined -I..)
gcc "${FLAGS[@]}" nt36523_test.c ../Nt36523.c -o "$out/chip"
gcc "${FLAGS[@]}" touch_report_test.c ../TouchReport.c -o "$out/report"
"$out/chip"
"$out/report"
