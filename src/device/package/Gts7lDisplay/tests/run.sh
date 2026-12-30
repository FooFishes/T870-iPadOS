#!/usr/bin/env bash
# 在电脑上检查显示驱动里不接触硬件的部分。scanout_test 和 slot_table_test 要用 UniXNU 的源码，没有设置 CORE 时跳过。
# 各项互不依赖，同时编译和运行，最多六项
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
C=(-Wall -Wextra -Werror -fsanitize=address,undefined -I.)
CXX=(g++ -std=c++17 "${C[@]}")

build() {
  case $1 in
    panel_link) gcc "${C[@]}" tests/panel_link_test.c PanelLink.c -o "$OUT/$1" ;;
    backlight_state) gcc "${C[@]}" -c PanelLink.c -o "$OUT/PanelLink.o" && "${CXX[@]}" tests/$1_test.cpp "$OUT/PanelLink.o" -o "$OUT/$1" ;;
    slot_table)
      gcc -c -I"$CORE/kits/ArmSmmu4K" "$CORE/kits/ArmSmmu4K/ArmSmmu4K.c" -o "$OUT/ArmSmmu4K.o"
      "${CXX[@]}" -I"$CORE/kits/ArmSmmu4K" tests/$1_test.cpp "$OUT/ArmSmmu4K.o" -o "$OUT/$1" ;;
    scanout)
      # 内核的头文件都换成 tests/host/KernelFake.h。DisplayMemory.cpp 按相对位置包含 SmmuBank.h，所以复制到别处，旁边放模拟的那个
      for h in IOKit/{IOLib,IOMemoryDescriptor,IOBufferMemoryDescriptor,IODeviceMemory,IOService} kern/{clock,sched_prim,thread} pexpert/pexpert; do
        mkdir -p "$OUT/include/${h%/*}"; echo '#include "KernelFake.h"' > "$OUT/include/$h.h"
      done
      mkdir -p "$OUT/copy/Gts7lDisplay" "$OUT/copy/Common"
      cp DisplayMemory.cpp "$OUT/copy/Gts7lDisplay"; cp tests/host/SmmuBank.h "$OUT/copy/Common"
      gcc -c -I"$CORE/kits/ArmSmmu4K" "$CORE/kits/ArmSmmu4K/ArmSmmu4K.c" -o "$OUT/scanout-ArmSmmu4K.o"
      "${CXX[@]}" -O1 -Wno-unused-function -Wno-subobject-linkage -Itests/host -I"$OUT/include" -isystem "$CORE/drivers/GopFramebuffer" -isystem "$CORE/kits/ArmSmmu4K" \
        tests/$1_test.cpp "$OUT/copy/Gts7lDisplay/DisplayMemory.cpp" "$OUT/scanout-ArmSmmu4K.o" -o "$OUT/$1" ;;
    *) "${CXX[@]}" tests/$1_test.cpp -o "$OUT/$1" ;;
  esac
}
check() {
  if (set -e; build "$1"; "$OUT/$1") > "$OUT/$1.txt" 2>&1; then echo "$1：$(tail -1 "$OUT/$1.txt")"
  else echo "失败：$1"; tail -20 "$OUT/$1.txt"; return 1; fi
}

TESTS=(panel_link backlight_state color_tables frame_timing handoff)
if [ -n "${CORE:-}" ]; then TESTS+=(slot_table scanout); else echo '没有设置 CORE，跳过 slot_table_test 和 scanout_test'; fi
failed=0
for t in "${TESTS[@]}"; do
  while [ "$(jobs -rp | wc -l)" -ge 6 ]; do sleep 0.05; done
  check "$t" & PIDS+=($!)
done
for p in "${PIDS[@]}"; do wait "$p" || failed=1; done
exit $failed
