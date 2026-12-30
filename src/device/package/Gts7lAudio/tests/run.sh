#!/usr/bin/env bash
# 在 Linux 上编译并运行不接触硬件的部分。互不依赖，同时进行
set -euo pipefail
cd "$(dirname "$0")"
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
cc=${CC:-gcc} cxx=${CXX:-g++}
checks="-g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all"
part() { local name=$1; shift; $cc -std=gnu11 $checks "$@" -o "$work/$name" -lm; "$work/$name"; }
# 驱动本身：在旁边建一个假的源码目录，它要的头文件都换成 fake_kernel.h
driver() {
  mkdir -p "$work/src/Gts7lAudio"
  cp ../Microphone.cpp ../*.h "$work/src/Gts7lAudio/"
  for header in IOKit/IOBufferMemoryDescriptor.h IOKit/IOLocks.h kern/clock.h kern/thread.h pexpert/pexpert.h Common/SmmuBank.h Gts7lDsp/DspLink.h Gts7lPcie/Rpmh.h; do
    mkdir -p "$work/src/$(dirname $header)"
    echo '#include "fake_kernel.h"' > "$work/src/$header"
  done
  for file in ../AudioRing.c ../MicLink.c ../TxMacro.c adsp.c; do $cc -std=gnu11 $checks -c $file -o "$work/$(basename $file).o"; done
  $cxx -std=gnu++20 $checks -I. -I"$work/src" -Wno-format-security -Wno-missing-field-initializers microphone_test.cpp "$work/src/Gts7lAudio/Microphone.cpp" "$work"/*.o -o "$work/driver"
  "$work/driver"
}
part ring audio_ring_test.c ../AudioRing.c &
part link mic_link_test.c adsp.c ../MicLink.c &
part macro tx_macro_test.c ../TxMacro.c &
driver &
result=0
for job in $(jobs -p); do wait "$job" || result=1; done
exit $result
