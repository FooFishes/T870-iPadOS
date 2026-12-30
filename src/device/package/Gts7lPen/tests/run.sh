#!/usr/bin/env bash
# 在电脑上检查手写笔和保护壳的规则，再让整个驱动对着模拟的芯片运行
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
checks="-g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -I.."
rules() { gcc $checks pen_logic_test.c ../PenLogic.c -lm -o "$out/rules"; "$out/rules"; }
# 在旁边建一个假的源码目录，它要的头文件都换成 fake_kernel.h
driver() {
  mkdir -p "$out/src/Gts7lPen"
  cp ../Gts7lPen.cpp ../PenLogic.h "$out/src/Gts7lPen/"
  for header in kern/clock.h kern/thread.h pexpert/pexpert.h Gts7lPcie/Rpmh.h Gts7lTouch/HidDevices.h Gts7lTouch/I2cBus.h; do
    mkdir -p "$out/src/$(dirname $header)"
    echo '#include "fake_kernel.h"' > "$out/src/$header"
  done
  gcc $checks -c ../PenLogic.c -o "$out/logic.o"
  g++ -std=gnu++20 $checks -I. -I"$out/src" -Wno-format-security -Wno-missing-field-initializers pen_driver_test.cpp "$out/src/Gts7lPen/Gts7lPen.cpp" "$out/logic.o" -o "$out/driver"
  "$out/driver"
}
rules & driver & result=0
for job in $(jobs -p); do wait "$job" || result=1; done
exit $result
