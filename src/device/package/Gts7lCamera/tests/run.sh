#!/usr/bin/env bash
# 相机里不接触硬件的部分，在电脑上测试
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
check() { # 名称 源文件…
  gcc -std=gnu11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined "$1-test.c" "${@:2}" -lm -o "$out/$1"
  "$out/$1"
}
check camera-logic ../CameraLogic.c ../Pattern.c
check turns ../Turns.c
check replace ../Replace.c
check flow ../plugin/Flow.c
check develop ../Pattern.c ../plugin/Develop.c ../plugin/Exposure.c
python3 -B settings-test.py
python3 -B jpeg-test.py
# 驱动本身：在旁边建一个假的源码目录，它要的头文件都换成 fakes/ 里的
mkdir -p "$out/src/Gts7lCamera/plugin" "$out/src/Common"
cp ../*.h ../*.c ../*.cpp "$out/src/Gts7lCamera/"
for header in IOKit/IOBufferMemoryDescriptor.h IOKit/IOLib.h IOKit/IODeviceTreeSupport.h IOKit/IOService.h IOKit/IOUserClient.h kern/clock.h kern/thread.h pexpert/pexpert.h; do
  mkdir -p "$out/src/$(dirname $header)"
  echo '#include "fakes/kernel.h"' > "$out/src/$header"
done
for header in Registers SmmuBank; do echo '#include "fakes/hardware.h"' > "$out/src/Common/$header.h"; done
options=(-g -O1 -Wall -Wextra -Werror -fsanitize=thread -I. "-I$out/src")
for file in Turns CameraLogic Pattern; do gcc -std=gnu11 "${options[@]}" -c "$out/src/Gts7lCamera/$file.c" -o "$out/$file.o" & done
for file in CameraService SensorCamera Receiver SyntheticCamera; do g++ -std=gnu++20 "${options[@]}" -Wno-format-security -Wno-missing-field-initializers -c "$out/src/Gts7lCamera/$file.cpp" -o "$out/$file.o" & done
g++ -std=gnu++20 "${options[@]}" -c driver-test.cpp -o "$out/driver-test.o" &
wait
g++ -fsanitize=thread "$out"/{driver-test,CameraService,SensorCamera,Receiver,Turns,CameraLogic}.o -o "$out/driver"
"$out/driver"
# 插件接在同一个内核服务上。它用到的系统接口由 fakes/system.c 模仿；块只有 clang 支持。转换画面的部分不检查线程，否则慢十倍
sed 's/{0x32AAABA7, {0}}/{0, {0}}/' ../plugin/Apple.h > "$out/src/Gts7lCamera/plugin/Apple.h"     # Linux 的锁全是 0 才表示空闲
for file in ../plugin/*.[ch]; do [ -e "$out/src/Gts7lCamera/plugin/$(basename $file)" ] || cp $file "$out/src/Gts7lCamera/plugin/"; done
mkdir -p "$out/src/Gts7lCamera/tests"
cp -r fakes plugin-test.c "$out/src/Gts7lCamera/tests/"
plugin="$out/src/Gts7lCamera"
objects=()
compile() { # 选项… 源文件
  local file=${*: -1}
  objects+=("$out/plugin-$(basename $file .c).o")
  clang -std=gnu11 -g -O2 -fblocks -Wall -Wextra -Werror -Wno-four-char-constants -Wno-multichar -Wno-format -Wno-incompatible-library-redeclaration -Ddlsym=fake_dlsym -Ddlopen=fake_dlopen \
    -Dpthread_setname_np=fake_setname "$@" -c -o "${objects[-1]}" &
}
for file in Stream Values Link Exposure Encoder Movie Notify Flow; do compile -fsanitize=thread "$plugin/plugin/$file.c"; done
compile "$plugin/plugin/Develop.c"
compile -fsanitize=thread "$plugin/tests/plugin-test.c"
compile -fsanitize=thread "$plugin/tests/fakes/system.c"
gcc -std=gnu11 -O1 -c fakes/message.c -o "$out/message.o" &
gcc -std=gnu11 -O2 -c ../Pattern.c -o "$out/pattern-fast.o" &
g++ -std=gnu++20 "${options[@]}" -c plugin-kernel.cpp -o "$out/plugin-kernel.o" &
wait
g++ -fsanitize=thread "${objects[@]}" "$out"/{message,pattern-fast,plugin-kernel,CameraService,SyntheticCamera,Turns}.o -o "$out/plugin"
"$out/plugin"
