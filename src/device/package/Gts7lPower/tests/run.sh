#!/usr/bin/env bash
# 在电脑上检查电池、按键、时钟、温控和状态记录的规则
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
gcc -Wall -Wextra -Werror -fsanitize=address,undefined -I.. power_logic_test.c ../PowerLogic.c -pthread -o "$out/test"
"$out/test"
