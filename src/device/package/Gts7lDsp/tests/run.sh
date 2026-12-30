#!/bin/bash
# 在电脑上检查协处理器驱动里不接触硬件的部分。有固件备份时（DSP_FIRMWARE 指向 t870/firmware），另外核对真实的固件文件
set -eu
cd "$(dirname "$0")"
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
build() { local out=$1; shift; gcc -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined "$@" -o "$OUT/$out"; }
FIRMWARE=${DSP_FIRMWARE:-}
REAL=()
if [ -f "$FIRMWARE/slpi/slpi.mdt" ]; then REAL+=("$FIRMWARE/slpi/slpi.mdt" 0x1500000); fi
if [ -f "$FIRMWARE/adsp/adsp.mdt" ]; then REAL+=("$FIRMWARE/adsp/adsp.mdt" 0x2c00000); fi
memory() { build memory dsp_memory_test.c ../DspImage.c ../SharedMemory.c ../Smp2p.c ../AopMail.c; "$OUT/memory" ${REAL[@]+"${REAL[@]}"}; }
glink() { build glink dsp_glink_test.c ../Glink.c; "$OUT/glink"; }
message() { build message dsp_message_test.c ../Qrtr.c ../ProcessState.c ../SensorMessages.c ../SensorControl.c; "$OUT/message"; }
queue() { build queue dsp_queue_test.c ../MessageQueue.c; "$OUT/queue"; }
calls() { build calls dsp_calls_test.c ../FastRpc.c ../DspFiles.c ../RemoteCalls.c; "$OUT/calls"; }
# 整个驱动文件：复制到一个假的源码目录里，内核的头文件换成参数里的那一个
fake() {
  local source=$1 header=$2 name; shift 2
  mkdir -p "$OUT/$source/Gts7lDsp"
  cp "../$source" ../*.h "$OUT/$source/Gts7lDsp/"
  for name in "$@"; do mkdir -p "$OUT/$source/$(dirname "$name")"; echo "#include \"$header\"" > "$OUT/$source/$name"; done
}
driver() { local tree=$OUT/$1 out=$2 test=$3; shift 3; g++ -std=gnu++20 -Wall -Wextra -Werror -Wno-missing-field-initializers -O1 -g -pthread -I. -I"$tree" "$test" "$tree/Gts7lDsp/${tree##*/}" "$@" -o "$OUT/$out"; }
start() {
  fake Gts7lDsp.cpp start_fakes.h Common/Registers.h kern/thread.h pexpert/pexpert.h
  driver Gts7lDsp.cpp start dsp_start_test.cpp -I"$OUT/Gts7lDsp.cpp/Gts7lDsp" -fsanitize=thread
  together "$OUT/start" 0 1 2
}
link() {
  local part parts=()
  fake DspLink.cpp link_fakes.h Common/Registers.h kern/thread.h kern/clock.h
  for part in Qrtr ProcessState MessageQueue Smp2p; do gcc -std=c11 -O1 -g -Wno-tsan -fsanitize=thread -c "../$part.c" -o "$OUT/link-$part.o"; parts+=("$OUT/link-$part.o"); done
  driver DspLink.cpp link dsp_link_test.cpp -I"$OUT/DspLink.cpp/Gts7lDsp" "${parts[@]}" -fsanitize=thread
  together "$OUT/link" 0 1 2 3
}
sensors() {
  local part parts=()
  fake DspSensors.cpp sensors_fakes.h Common/SmmuBank.h kern/thread.h kern/clock.h IOKit/IOBufferMemoryDescriptor.h
  for part in Qrtr SensorMessages SensorControl FastRpc DspFiles RemoteCalls; do gcc -std=c11 -O1 -g -fsanitize=address,undefined -c "../$part.c" -o "$OUT/$part.o"; parts+=("$OUT/$part.o"); done
  driver DspSensors.cpp sensors dsp_sensors_test.cpp "${parts[@]}" -fsanitize=address,undefined
  together "$OUT/sensors" 0 1 2 3 4 5 6
}
# 同一个程序的几个用例同时运行，每个是单独的进程
together() {
  local program=$1 which jobs=() bad=0; shift
  [ -x "$program" ] || return 1
  for which in "$@"; do "$program" "$which" & jobs+=($!); done
  for which in "${jobs[@]}"; do wait "$which" || bad=1; done
  return $bad
}
# 各部分互不依赖，也同时进行
JOBS=() RESULT=0
for part in memory glink message queue calls start link sensors; do (set -e; "$part") || echo "$part: FAILED" > "$OUT/$part.failed" & JOBS+=($!); done
wait "${JOBS[@]}"
for part in "$OUT"/*.failed; do [ -f "$part" ] && { cat "$part"; RESULT=1; }; done
exit $RESULT
