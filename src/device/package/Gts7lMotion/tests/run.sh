#!/usr/bin/env bash
# 在电脑上检查传感器读数的换算、事件的格式和方向的判断
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
gcc -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined motion_event_test.c ../MotionEvent.c -lm -o "$out/test"
"$out/test"
