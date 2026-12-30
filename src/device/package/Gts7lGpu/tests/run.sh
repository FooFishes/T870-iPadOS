#!/usr/bin/env bash
# 在电脑上检查图形核心驱动。a650_ring_test 和 gpu_service_test 要用 UniXNU 的源码，没有设置 CORE 时跳过
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
C=(gcc -Wall -Wextra -Werror -fsanitize=address,undefined -I.)
"${C[@]}" tests/gpu_core_test.c GpuCore.c -o "$OUT/gpu_core"
"${C[@]}" tests/gpu_coherence_test.c -o "$OUT/gpu_coherence"
"${C[@]}" tests/gpu_streams_test.c GpuStreams.c -o "$OUT/gpu_streams"
"${C[@]}" tests/secure_firmware_test.c SecureFirmware.c -o "$OUT/secure_firmware"
TESTS=(gpu_core gpu_coherence gpu_streams secure_firmware)
if [ -n "${CORE:-}" ]; then
  PM4=$CORE/kits/AdrenoPM4 RING=$CORE/drivers/Adreno740 MESA=$CORE/drivers/NativeMetal/cpp/pm4-a740/third_party/mesa-registers/generated
  "${C[@]}" -DMESA_REGISTERS -isystem "$MESA" tests/gpu_core_test.c GpuCore.c -o "$OUT/gpu_core_mesa"
  gcc -c -I"$PM4" "$PM4/AdrenoPM4.c" -o "$OUT/pm4.o"
  for f in GpuCore GpuStreams; do gcc -c -I. $f.c -o "$OUT/$f.o"; done
  CXX=(g++ -std=c++17 -O1 -Wall -Wextra -Werror -Wno-volatile -fsanitize=address,undefined)
  "${CXX[@]}" -DMESA_REGISTERS -Itests/host -I. -I"$RING" -I"$PM4" -isystem "$MESA" tests/a650_ring_test.cpp A650Ring.cpp "$OUT/pm4.o" -o "$OUT/a650_ring"
  g++ -std=c++17 -O1 -Wno-subobject-linkage -Itests/host/service -Itests/host -I. -I"$RING" -I"$PM4" tests/gpu_service_test.cpp A650Ring.cpp "$OUT/GpuCore.o" "$OUT/GpuStreams.o" "$OUT/pm4.o" -o "$OUT/gpu_service"
  TESTS+=(gpu_core_mesa a650_ring gpu_service)
else
  echo '没有设置 CORE，跳过 a650_ring_test 和 gpu_service_test'
fi
for t in "${TESTS[@]}"; do "$OUT/$t" > "$OUT/$t.txt" 2>&1 || { echo "失败：$t"; tail -20 "$OUT/$t.txt"; exit 1; }; echo "$t：$(tail -1 "$OUT/$t.txt")"; done
