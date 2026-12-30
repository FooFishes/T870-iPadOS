#!/usr/bin/env bash
# 在电脑上检查显示驱动里不接触硬件的部分。slot_table_test 要用 UniXNU 的 ArmSmmu4K，没有设置 CORE 时跳过
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
C=(-Wall -Wextra -Werror -fsanitize=address,undefined -I.)
CXX=(g++ -std=c++17 "${C[@]}")
gcc "${C[@]}" -c PanelLink.c -o "$OUT/PanelLink.o"
gcc "${C[@]}" tests/panel_link_test.c "$OUT/PanelLink.o" -o "$OUT/panel_link"
"${CXX[@]}" tests/backlight_state_test.cpp "$OUT/PanelLink.o" -o "$OUT/backlight_state"
for t in color_tables frame_timing handoff; do "${CXX[@]}" tests/${t}_test.cpp -o "$OUT/$t"; done
TESTS=(panel_link backlight_state color_tables frame_timing handoff)
if [ -n "${CORE:-}" ]; then
  gcc -c -I"$CORE/kits/ArmSmmu4K" "$CORE/kits/ArmSmmu4K/ArmSmmu4K.c" -o "$OUT/ArmSmmu4K.o"
  "${CXX[@]}" -I"$CORE/kits/ArmSmmu4K" tests/slot_table_test.cpp "$OUT/ArmSmmu4K.o" -o "$OUT/slot_table"
  TESTS+=(slot_table)
else
  echo '没有设置 CORE，跳过 slot_table_test'
fi
for t in "${TESTS[@]}"; do "$OUT/$t" > "$OUT/$t.txt" 2>&1 || { echo "失败：$t"; tail -20 "$OUT/$t.txt"; exit 1; }; echo "$t：$(tail -1 "$OUT/$t.txt")"; done
