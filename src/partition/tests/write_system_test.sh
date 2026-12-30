#!/usr/bin/env bash
# write-system.sh 的测试，由 run.sh 运行。平板是一个目录：分区是普通文件，adb、wsl、cygpath 都换成假的，不会碰到真的设备。
# 脚本复制到临时目录里运行，临时文件也都在那里。用法：write_system_test.sh [另一份 src 目录]
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
src=$(cd "${1:-$here/../..}" && pwd)
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
total=0 failed=0
mkdir -p "$work"/{bin,repo/src,repo/t870/partition,source}
cp -r "$src/partition" "$work/repo/src/"
mkdir "$work/repo/src/remote"; cp "$src/remote/pad.sh" "$work/repo/src/remote/"
python3 -B - "$work/source" "$here" <<'P'
import importlib.util, sys
from pathlib import Path
spec = importlib.util.spec_from_file_location('image_test', sys.argv[2] + '/image_test.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m); m.make(Path(sys.argv[1]))
P
export PAD_ROOT=$work/pad SYSTEM=$work/source/disk.img PAD=local CHUNK=128 REAL_PATH=$PATH FAKE=$work/bin

cat > "$work/bin/wsl" <<'W'
#!/bin/bash
[ "$1 $3" = "-d --" ] || exit 9
shift 3
if [ "$1" = clang ]; then
  # 平板的程序改成编译本机的；discard 换成把文件清零的假程序
  out=${*: -1}
  case "$*" in *discard.c*) cp "$FAKE/discard" "$out"; exit ;; esac
  args=(); for a in "$@"; do [[ $a = --target=* ]] || args+=("$a"); done
  exec "${args[@]}"
fi
exec "$@"
W
cat > "$work/bin/discard" <<'W'
#!/bin/bash
echo discard >> "$PAD_ROOT/calls"
[ -z "${DISCARD_FAILS:-}" ] || exit 95
size=$(stat -c %s "$1")
: > "$1"; truncate -s "$size" "$1"
# 有的内容没有丢弃干净，在原来的抽查范围之外
[ -z "${DISCARD_LEAVES:-}" ] || printf old | dd of="$1" bs=4096 seek="$DISCARD_LEAVES" conv=notrunc status=none
W
printf '#!/bin/bash\necho "${*: -1}"\n' > "$work/bin/cygpath"
printf '#!/bin/bash\necho "不应当连接远程电脑" >&2; exit 9\n' > "$work/bin/ssh"
cat > "$work/bin/adb" <<'W'
#!/bin/bash
local_paths() { sed -e "s#/tmp/#$PAD_ROOT/tmp/#g" -e "s#/tmp #$PAD_ROOT/tmp #g" -e "s#/dev/block/#$PAD_ROOT/dev/block/#g" -e "s#/sys/class/block#$PAD_ROOT/sys#g" -e "s#/proc/mounts#$PAD_ROOT/mounts#g" -e "s#/proc/sys/vm/drop_caches#$PAD_ROOT/drop#g"; }
case $1 in
  devices) printf 'List of devices attached\nfake\trecovery\n' ;;
  push)
    if [[ $3 = *.sh ]]; then local_paths < "$2" > "$PAD_ROOT$3"; else cp "$2" "$PAD_ROOT$3"; fi
    [ "${BAD_PUSH:-}" != "${3##*/}" ] || truncate -s -1 "$PAD_ROOT$3" ;;
  shell)
    shift
    if [ $# -gt 0 ]; then echo "$*" | local_paths > "$PAD_ROOT/script"; else local_paths > "$PAD_ROOT/script"; fi
    PATH=$PAD_ROOT/bin:$PATH sh "$PAD_ROOT/script" 2>&1 < /dev/null | sed "s#$PAD_ROOT##g" ;;
  *) exit 9 ;;
esac
W
chmod +x "$work"/bin/*
export PATH=$work/bin:$PATH

fresh() { # 平板上的分区里都是旧内容，比需要的大一些
  rm -rf "$PAD_ROOT"; mkdir -p "$PAD_ROOT"/{tmp,bin,sys,dev/block/by-name}
  local n=36 name blocks
  while read -r name blocks; do
    yes "old data of $name" | head -c $((blocks * 4096)) > "$PAD_ROOT/dev/block/sda$n" || true
    ln -s "../sda$n" "$PAD_ROOT/dev/block/by-name/$name"
    mkdir "$PAD_ROOT/sys/sda$n"; echo $((blocks * 8)) > "$PAD_ROOT/sys/sda$n/size"; echo "PARTNAME=$name" > "$PAD_ROOT/sys/sda$n/uevent"
    n=$((n + 1))
  done <<< $'ipados-os 300\nipados-systemos 288\nipados-hashes 80\nipados-data 6100'
  echo "tmpfs /tmp tmpfs rw 0 0" > "$PAD_ROOT/mounts"
  rm -rf "$work/old"; cp -r "$PAD_ROOT/dev" "$work/old"
}
run() { status=0; (cd / && bash "$work/repo/src/partition/write-system.sh" "$@") > "$work/out" 2>&1 < /dev/null || status=$?; }
expect() { # 说明，然后是要成立的命令
  local what=$1; shift; total=$((total + 1))
  if ! "$@"; then failed=$((failed + 1)); echo "失败：$what"; sed 's/^/    /' "$work/out" | tail -12; fi
}
says() { grep -q -- "$1" "$work/out"; }
ok() { [ $status = 0 ]; }
bad() { [ $status != 0 ]; }
same() { local n; for n in "$@"; do cmp -s "$PAD_ROOT/dev/block/sda$n" "$work/old/block/sda$n" || return 1; done; }   # 没有改动
written() { # 分区开头与系统盘相同，后面原有的内容不变
  local n label first blocks
  for n in "$@"; do
    label=$(awk -F= '{ print $2 }' "$PAD_ROOT/sys/sda$n/uevent")
    read -r first blocks < <(python3 -B -c 'import sys; sys.path.insert(0, sys.argv[1]); import image; print(*image.Disk(sys.argv[2]).part(sys.argv[3]))' "$here/.." "$SYSTEM" "$label")
    [ "$n" != 38 ] || blocks=$((blocks - 65))   # 校验数据后面的重启记录和菜单默认项要保留
    cmp -s <(dd if="$SYSTEM" bs=4096 skip="$first" count="$blocks" status=none) <(head -c $((blocks * 4096)) "$PAD_ROOT/dev/block/sda$n") || return 1
    [ "$n" = 39 ] || cmp -s <(tail -c +$((blocks * 4096 + 1)) "$work/old/block/sda$n") <(tail -c +$((blocks * 4096 + 1)) "$PAD_ROOT/dev/block/sda$n") || return 1
  done
}
unfinished() { cmp -s <(head -c 4096 /dev/zero) <(head -c 4096 "$PAD_ROOT/dev/block/sda$1"); }   # 第 0 块是零，不会被当成可用的

fresh; run
expect "没有参数时成功" ok
expect "没有参数时更新三个系统分区" written 36 37 38
expect "没有参数时保留数据分区" same 39
expect "没有参数时说明数据分区不动" says "ipados-data 不动"
fresh; run --reset-data
expect "--reset-data 成功" ok
expect "--reset-data 写入全部四个分区" written 36 37 38 39
expect "--reset-data 事先说明数据会丢失" says "ipados-data -> /dev/block/sda39，6000 块，清空后重写"
fresh; run ipados-data
expect "只写 ipados-data 成功" ok
expect "只写 ipados-data 时数据卷完整" written 39
expect "只写 ipados-data 时系统分区不动" same 36 37 38
expect "写之前列出目标" says "将写入平板"
fresh; run ipados-os
expect "只写 ipados-os 成功" ok
expect "只写 ipados-os" written 36
expect "只写 ipados-os 时其他分区不动" same 37 38 39
fresh; run --reset-data --check
expect "--check 成功" ok
expect "--check 不写入" same 36 37 38 39
fresh; run --wipe
expect "不认识的参数" bad
expect "不认识的参数不写入" same 36 37 38 39

# 任何一个目标或来源不对，整批都不写
fresh; echo "/dev/block/sda39 /mnt f2fs rw 0 0" >> "$PAD_ROOT/mounts"; sed -i "s#^/dev/block/#$PAD_ROOT/dev/block/#" "$PAD_ROOT/mounts"; run --reset-data
expect "数据分区挂载着" bad
expect "数据分区挂载着时系统分区也不写" same 36 37 38 39
fresh; echo $((72 * 8)) > "$PAD_ROOT/sys/sda38/size"; run   # 校验数据 8 块，后面要留 65 块
expect "分区太小" bad
expect "分区太小时不写入" same 36 37 38 39
fresh; echo PARTNAME=userdata > "$PAD_ROOT/sys/sda37/uevent"; run
expect "分区名称不符" bad
expect "分区名称不符时不写入" same 36 37 38 39
cp "$SYSTEM" "$work/source/keep"
fresh; size=$(stat -c %s "$SYSTEM"); truncate -s $((size / 2)) "$SYSTEM"; run --reset-data
expect "系统盘被截断" bad
expect "系统盘被截断时不写入" same 36 37 38 39
truncate -s "$size" "$SYSTEM"; run --reset-data
expect "系统盘截断后又补长" bad
expect "系统盘截断后又补长时不写入" same 36 37 38 39
cp "$work/source/keep" "$SYSTEM"; printf x | dd of="$SYSTEM" bs=4096 seek=$((256 + 299)) conv=notrunc status=none; run
expect "系统分区的内容与校验数据不符" bad
expect "系统分区的内容不符时不写入" same 36 37 38 39
cp "$work/source/keep" "$SYSTEM"

# 传输和写入途中出错
fresh; BAD_PUSH=chunk.bin run
expect "系统分区传输出错" bad
expect "第一段传输出错时不写入" same 36 37 38 39
fresh; BAD_PUSH=data.bin run ipados-data
expect "数据卷传输出错" bad
expect "数据卷传输出错时不清空" same 39
fresh; DISCARD_FAILS=1 run ipados-data
expect "丢弃失败" bad
expect "丢弃失败时不写入" same 39
fresh; DISCARD_LEAVES=5000 run ipados-data
expect "没有清空干净，位置不在写入的范围里" bad
expect "没有清空干净的数据分区不能使用" unfinished 39
expect "没有清空干净时说明没有写完" says "没有写完：ipados-data"
fresh; printf '#!/bin/bash\nfor a in "$@"; do [ "$a" != seek=2047 ] || exit 1; done\nexec /usr/bin/dd "$@"\n' > "$PAD_ROOT/bin/dd"; chmod +x "$PAD_ROOT/bin/dd"; run ipados-data
expect "数据卷写到一半失败" bad
expect "写到一半的数据分区不能使用" unfinished 39
fresh; printf '#!/bin/bash\nfor a in "$@"; do [ "$a" != seek=256 ] || exit 1; done\nexec /usr/bin/dd "$@"\n' > "$PAD_ROOT/bin/dd"; chmod +x "$PAD_ROOT/bin/dd"; run ipados-os
expect "系统分区写到一半失败" bad
expect "写到一半的系统分区不能使用" unfinished 36
rm "$PAD_ROOT/bin/dd"; run ipados-os
expect "重新运行后完成" ok
expect "重新运行后内容完整" written 36
# 写入时没有报错，但是有一块没有真正写进去
fresh; printf '#!/bin/bash\n/usr/bin/dd "$@"; r=$?; for a in "$@"; do [ "$a" != seek=128 ] || printf z | /usr/bin/dd of="$PAD_ROOT/dev/block/sda36" bs=4096 seek=200 conv=notrunc status=none; done; exit $r\n' > "$PAD_ROOT/bin/dd"; chmod +x "$PAD_ROOT/bin/dd"; run ipados-os
expect "读回不一致" bad
expect "读回不一致的系统分区不能使用" unfinished 36
echo "write-system.sh：$total 项，$failed 项失败"
[ "$failed" = 0 ]
