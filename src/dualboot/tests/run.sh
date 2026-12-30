#!/usr/bin/env bash
# 选择程序里不访问硬件的部分，在电脑上测试。可以给出设备树文件，用来测试改 ramdisk 位置的代码
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
flags=(-std=gnu11 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
gcc "${flags[@]}" logic_test.c ../stage/Menu.c ../stage/Record.c -o "$work/logic"
"$work/logic" "$@"
package=../../uefi/Platforms/Samsung/gts7lwifiPkg
gcc "${flags[@]}" -DHOST_TEST -I../stage/shim -I$package/Include recovery_test.c $package/Library/PlatformSecLib/ResetMark.c -o "$work/recovery"
"$work/recovery"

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
echo "record.sh 通过（${#shells[@]} 种 shell）"
