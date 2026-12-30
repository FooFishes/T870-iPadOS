#!/bin/sh
# 在 Linux 上编译并运行不接触硬件的部分
set -e
cd "$(dirname "$0")"
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
build="${CC:-gcc} -std=gnu11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all"
$build audio_ring_test.c ../AudioRing.c -o "$work/ring" -lm
"$work/ring"
$build mic_link_test.c adsp.c ../MicLink.c -o "$work/link"
"$work/link"
$build tx_macro_test.c ../TxMacro.c -o "$work/macro"
"$work/macro"
# 驱动本身：在旁边建一个假的源码目录，它要的头文件都换成 fake_kernel.h
mkdir -p "$work/src/Gts7lAudio"
cp ../Microphone.cpp ../*.h "$work/src/Gts7lAudio/"
for header in IOKit/IOBufferMemoryDescriptor.h IOKit/IOLocks.h kern/clock.h kern/thread.h pexpert/pexpert.h Common/SmmuBank.h Gts7lDsp/DspLink.h Gts7lPcie/Rpmh.h; do
  mkdir -p "$work/src/$(dirname $header)"
  echo '#include "fake_kernel.h"' > "$work/src/$header"
done
options="-g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I. -I$work/src"
for file in ../AudioRing.c ../MicLink.c ../TxMacro.c adsp.c; do ${CC:-gcc} -std=gnu11 $options -c $file -o "$work/$(basename $file).o"; done
${CXX:-g++} -std=gnu++20 $options -Wno-format-security -Wno-missing-field-initializers microphone_test.cpp "$work/src/Gts7lAudio/Microphone.cpp" "$work"/*.o -o "$work/driver"
"$work/driver"
