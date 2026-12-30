#!/usr/bin/env bash
# 在电脑上检查 PCIe 和供电请求里不接触硬件的部分
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
${CC:-gcc} -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined -I. tests/pcie_logic_test.c PcieLogic.c -o "$OUT/test"
"$OUT/test" | tail -1
