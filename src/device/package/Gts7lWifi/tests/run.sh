#!/bin/bash
# 在电脑上检查 Wi-Fi 驱动里不依赖硬件的部分。需要上游组件 Ath12kWifi 下载好的源码（消息格式，以及作为对照的 wpa_supplicant）
set -eu
cd "$(dirname "$0")"
COMPONENT=${ATH12K_WIFI:-$HOME/unixnu/Ath12kWifi}; WPA=$(echo "$COMPONENT"/deps/wpa_supplicant-*/src); OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
FLAGS=(-O1 -g -fsanitize=address,undefined)
memory() { gcc -Wall -Wextra -Werror "${FLAGS[@]}" -I.. wifi_memory_test.c ../WifiMemory.c -o "$OUT/memory"; "$OUT/memory"; }
station() {
  local f jobs=()
  for f in sha1 sha1-internal sha1-prf sha1-pbkdf2 aes-wrap aes-internal aes-internal-enc; do
    gcc -w "${FLAGS[@]}" -DCONFIG_NO_STDOUT_DEBUG -DCONFIG_CRYPTO_INTERNAL -I"$WPA" -I"$WPA/utils" -c "$WPA/crypto/$f.c" -o "$OUT/$f.o" & jobs+=($!)
  done
  for f in "${jobs[@]}"; do wait "$f"; done
  gcc -Wall -Wextra -Werror "${FLAGS[@]}" -I.. -I"$COMPONENT/include" wifi_station_test.c ../WifiStation.c ../WifiKeys.c "$COMPONENT/src/nw_control_wire.c" "$OUT"/*.o -o "$OUT/station"
  "$OUT/station"
}
system() { gcc -Wall -Wextra -Werror "${FLAGS[@]}" -I"$COMPONENT/include" wifi_system_test.c ../WifiSystem.c -o "$OUT/system"; "$OUT/system"; }
# 编译脚本的增量编译，用现做的几个小文件
build() { python3 -B build_test.py; }
# 四部分互不相关，同时进行
PARTS=()
for part in memory station system build; do (set -e; $part) & PARTS+=($!); done
RESULT=0
for part in "${PARTS[@]}"; do wait "$part" || RESULT=1; done
exit $RESULT
