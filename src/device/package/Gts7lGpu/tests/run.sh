#!/usr/bin/env bash
# 在电脑上检查图形核心驱动。a650_ring_test、gpu_service_test 和 gpu_speed_test 要用 UniXNU 的源码，没有设置 CORE 时跳过。
# 各项互不依赖，同时编译和运行，最多六项
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
CORE=${CORE:-}
PM4=$CORE/kits/AdrenoPM4 RING=$CORE/drivers/Adreno740 MESA=$CORE/drivers/NativeMetal/cpp/pm4-a740/third_party/mesa-registers/generated
C=(gcc -Wall -Wextra -Werror -fsanitize=address,undefined -I.)

build() {
  case $1 in
    gpu_core) "${C[@]}" tests/gpu_core_test.c GpuCore.c -o "$OUT/$1" ;;
    gpu_coherence) "${C[@]}" tests/gpu_coherence_test.c -o "$OUT/$1" ;;
    gpu_streams) "${C[@]}" tests/gpu_streams_test.c GpuStreams.c -o "$OUT/$1" ;;
    secure_firmware) "${C[@]}" tests/secure_firmware_test.c SecureFirmware.c -o "$OUT/$1" ;;
    gpu_core_mesa) "${C[@]}" -DMESA_REGISTERS -isystem "$MESA" tests/gpu_core_test.c GpuCore.c -o "$OUT/$1" ;;
    gpu_speed) "${C[@]}" -O1 -isystem "$CORE/kits/AdrenoFirmware" tests/gpu_speed_test.c GpuSpeed.c ../Gts7lPower/PowerLogic.c -o "$OUT/$1" ;;
    a650_ring)
      gcc -c -I"$PM4" "$PM4/AdrenoPM4.c" -o "$OUT/$1.pm4.o"
      g++ -std=c++17 -O1 -Wall -Wextra -Werror -Wno-volatile -fsanitize=address,undefined -DMESA_REGISTERS -Itests/host -I. -I"$RING" -I"$PM4" -isystem "$MESA" \
        tests/a650_ring_test.cpp A650Ring.cpp "$OUT/$1.pm4.o" -o "$OUT/$1" ;;
    gpu_service)
      gcc -c -I"$PM4" "$PM4/AdrenoPM4.c" -o "$OUT/$1.pm4.o"
      for f in GpuCore GpuStreams; do gcc -c -I. $f.c -o "$OUT/$f.o"; done
      g++ -std=c++17 -O1 -Wno-subobject-linkage -Itests/host/service -Itests/host -I. -I"$RING" -I"$PM4" \
        tests/gpu_service_test.cpp A650Ring.cpp "$OUT/GpuCore.o" "$OUT/GpuStreams.o" "$OUT/$1.pm4.o" -o "$OUT/$1" ;;
  esac
}
check() {
  if (set -e; build "$1"; "$OUT/$1") > "$OUT/$1.txt" 2>&1; then echo "$1：$(tail -1 "$OUT/$1.txt")"
  else echo "失败：$1"; tail -20 "$OUT/$1.txt"; return 1; fi
}

TESTS=(gpu_core gpu_coherence gpu_streams secure_firmware)
if [ -n "$CORE" ]; then TESTS+=(gpu_core_mesa gpu_speed a650_ring gpu_service); else echo '没有设置 CORE，跳过 a650_ring_test、gpu_service_test 和 gpu_speed_test'; fi
failed=0
for t in "${TESTS[@]}"; do
  while [ "$(jobs -rp | wc -l)" -ge 6 ]; do sleep 0.05; done
  check "$t" & PIDS+=($!)
done
for p in "${PIDS[@]}"; do wait "$p" || failed=1; done
exit $failed
