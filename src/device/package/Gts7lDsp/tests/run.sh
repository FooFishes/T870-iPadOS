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
calls() { build calls dsp_calls_test.c ../FastRpc.c ../DspFiles.c ../RemoteCalls.c; "$OUT/calls"; }
PARTS=(memory glink message calls)
RESULT=0
for part in "${PARTS[@]}"; do (set -e; "$part") || { echo "$part: FAILED"; RESULT=1; }; done
exit $RESULT
