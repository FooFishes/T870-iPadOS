#!/usr/bin/env bash
# 选择程序和制作镜像的脚本，在电脑上测试；硬件由测试模拟。可以给出设备树文件的完整路径，用来测试改 ramdisk 位置的代码
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
flags=(-std=gnu11 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
gcc "${flags[@]}" logic_test.c ../stage/Menu.c ../stage/Record.c -o "$work/logic"
"$work/logic" "$@"
package=../../uefi/Platforms/Samsung/gts7lwifiPkg
gcc "${flags[@]}" -DHOST_TEST -I../stage/shim -I$package/Include recovery_test.c $package/Library/PlatformSecLib/ResetMark.c -o "$work/recovery"
"$work/recovery"
# 主流程用真机的内存地址，与 AddressSanitizer 自己占用的范围冲突
gcc -std=gnu11 -g -Wall -Wextra -Werror -fsanitize=undefined -fno-sanitize-recover=all -DHOST_TEST -I../stage/shim -I$package/Include \
  stage_test.c ../stage/Stage.c ../stage/Menu.c ../stage/Record.c ../stage/Copy.c -o "$work/stage"
"$work/stage"
for build in -UQEMU_TEST -DQEMU_TEST; do   # 真机版和 QEMU 测试版
  gcc "${flags[@]}" -DHOST_TEST $build -I../stage/shim -I$package/Include storage_test.c ../stage/{Storage,Record,Stage,Menu,Copy}.c \
    ../../device/package/Gts7lUfs/UfsCore.c -o "$work/storage"
  scenes=$("$work/storage")
  for ((scene = 0; scene < scenes; scene++)); do "$work/storage" $scene; done
  "$work/storage" menu
done
python3 -B build_test.py

# record.sh 与 Record.c 的格式一致，只动最后一块，不覆盖别的内容
disk=$work/hashes; head -c $((18432 * 4096)) /dev/zero > "$disk"
printf 'keep' | dd of="$disk" bs=4096 seek=18430 conv=sync,notrunc 2>/dev/null
before=$(head -c $((18431 * 4096)) "$disk" | sha256sum)
shells=(sh); command -v busybox > /dev/null && shells+=("busybox sh")
for shell in "${shells[@]}"; do
  record() { DEVICE=$disk START=36225536 $shell ../record.sh "$1" > "$work/out"; }
  record ipados; "$work/logic" --record "$disk" 36243967 2
  record show; grep -q "：ipados" "$work/out"
  record android; "$work/logic" --record "$disk" 36243967 1
done
[ "$before" = "$(head -c $((18431 * 4096)) "$disk" | sha256sum)" ] && [ "$(wc -c < "$disk")" = $((18432 * 4096)) ]
printf 'other' | dd of="$disk" bs=4096 seek=18431 conv=notrunc 2>/dev/null
if DEVICE=$disk START=36225536 sh ../record.sh ipados > "$work/out"; then echo "失败：覆盖了别的内容"; exit 1; fi

# 没有把握时一次也不写。假的 dd 模拟读取的各种失败，并记下写入
mkdir "$work/bin"
cat > "$work/bin/dd" <<'D'
#!/bin/bash
case "$*" in *of=*) echo write >> "$FAKE/writes"; exec /usr/bin/dd "$@" ;; esac
case $READ in
  nothing) exit 1 ;;                                     # 读错，没有输出
  four) head -c 4 /dev/zero ;;                           # 只返回 4 个字节，却说成功
  almost) head -c 4095 /dev/zero ;;
  zeros) head -c 4096 /dev/zero; exit 1 ;;               # 返回了整块的 0，但报告出错
  tail) /usr/bin/dd "$@" | head -c 4095; exit 1 ;;       # 有效的记录，读到最后出错
  *) exec /usr/bin/dd "$@" ;;
esac
D
chmod +x "$work/bin/dd"
fake() { READ=$1 FAKE=$work PATH=$work/bin:$PATH DEVICE=$disk START=36225536 sh ../record.sh "$2" > "$work/out" 2>&1; }
empty() { head -c 4096 /dev/zero | dd of="$disk" bs=4096 seek=18431 conv=notrunc 2>/dev/null; }
bad=0
for read in nothing four almost zeros tail; do
  empty; [ $read != tail ] || DEVICE=$disk START=36225536 sh ../record.sh android > /dev/null
  rm -f "$work/writes"; sum=$(sha256sum < "$disk")
  if fake $read ipados || [ -e "$work/writes" ] || [ "$sum" != "$(sha256sum < "$disk")" ]; then echo "失败：读取出错（$read）仍然写入"; bad=1; fi
done
# 头部是我们的记录，后面有别的内容
empty; DEVICE=$disk START=36225536 sh ../record.sh android > /dev/null
printf x | dd of="$disk" bs=1 seek=$((18431 * 4096 + 512)) conv=notrunc 2>/dev/null
if fake whole ipados || [ -e "$work/writes" ]; then echo "失败：覆盖了记录后面的内容"; bad=1; fi
empty; fake whole ipados; "$work/logic" --record "$disk" 36243967 2     # 假的 dd 不出错时能写
[ $bad = 0 ]
echo "record.sh 通过（${#shells[@]} 种 shell）"
