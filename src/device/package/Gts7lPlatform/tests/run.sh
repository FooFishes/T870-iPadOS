#!/usr/bin/env bash
# 在电脑上检查调频、关机期限和重启记录的排列
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
for pair in cpu_governor_test:CpuGovernor.c shutdown_test:ShutdownLogic.c last_record_test:LastRecord.c; do
  ${CC:-gcc} -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -fsanitize=address,undefined -I. "tests/${pair%:*}.c" "${pair#*:}" -o "$OUT/test" && "$OUT/test" | tail -1
done
