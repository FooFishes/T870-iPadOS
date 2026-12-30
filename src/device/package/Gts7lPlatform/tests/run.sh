#!/usr/bin/env bash
# 在电脑上检查调频和关机期限的计算
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
for pair in cpu_governor_test:CpuGovernor.c shutdown_test:ShutdownLogic.c; do
  ${CC:-gcc} -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined -I. "tests/${pair%:*}.c" "${pair#*:}" -o "$OUT/test" && "$OUT/test" | tail -1
done
