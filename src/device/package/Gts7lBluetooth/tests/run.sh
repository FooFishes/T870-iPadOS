#!/bin/bash
# 在 Linux 上检查蓝牙驱动。参数是固件目录
set -eu
cd "$(dirname "$0")"
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
options="-g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all"
protocol() { ${CC:-gcc} -std=gnu11 $options bluetooth_protocol_test.c ../BluetoothProtocol.c -o "$work/protocol"; "$work/protocol" "$1"; }
# 整个驱动：复制到一个假的源码目录里，内核的头文件都换成 bluetooth_fakes.h
driver() {
  local tree=$work/src/Gts7lBluetooth header name parts=() jobs=() result=0
  mkdir -p "$tree" "$work/src/Gts7lPcie"
  cp ../*.cpp ../*.h "$tree/"; cp ../../Gts7lPcie/PcieDevice.h "$work/src/Gts7lPcie/"
  for header in IOKit/{IODeviceTreeSupport,IOLib,IORegistryEntry,IOBufferMemoryDescriptor}.h kern/thread.h pexpert/pexpert.h sys/{kern_control,kpi_mbuf,proc,systm,termios}.h Common/Registers.h; do
    mkdir -p "$work/src/$(dirname "$header")"; echo '#include "bluetooth_fakes.h"' > "$work/src/$header"
  done
  # 头文件里有模板，不能放在 extern "C" 里，所以先包含一次
  local flags="$options -I. -I$work/src -I$tree -include bluetooth_fakes.h -Wno-missing-field-initializers -Wno-format-security -pthread"
  ${CC:-gcc} -std=gnu11 $options -c ../BluetoothProtocol.c -o "$work/BluetoothProtocol.o" & jobs+=($!)
  for name in "$tree/Gts7lBluetooth" "$tree/SerialPort" bluetooth_driver_test; do ${CXX:-g++} -std=gnu++20 $flags -c "$name.cpp" -o "$work/$(basename "$name").o" & jobs+=($!); done
  for name in "${jobs[@]}"; do wait "$name"; done
  ${CXX:-g++} -fsanitize=address,undefined -pthread "$work"/{BluetoothProtocol,Gts7lBluetooth,SerialPort,bluetooth_driver_test}.o -o "$work/driver"
  # 每次四个。每个最多 20 秒，正常时不到 1 秒
  read -ra parts <<< "$("$work/driver")"
  local at
  for ((at = 0; at < ${#parts[@]}; at += 4)); do
    jobs=()
    for name in "${parts[@]:at:4}"; do { timeout 20 "$work/driver" "$name" > "$work/$name.txt" 2>&1 || { echo "$name: FAILED"; cat "$work/$name.txt"; exit 1; }; } & jobs+=($!); done
    for name in "${jobs[@]}"; do wait "$name" || result=1; done
  done
  [ $result = 0 ] && echo "整个驱动：${#parts[@]} 个情形通过"
  return $result
}
result=0
(set -e; protocol "${1:-../../../../../t870/firmware/bt}") & first=$!
(set -e; driver) || result=1
wait $first || result=1
exit $result
