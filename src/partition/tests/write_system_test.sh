#!/usr/bin/env bash
# write-system.sh 的测试，由 run.sh 运行。平板是一个目录：分区是普通文件，adb、wsl、cygpath 都换成假的，不会碰到真的设备。
# 脚本复制到临时目录里运行，临时文件也都在那里。用法：write_system_test.sh [另一份 src 目录]
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
src=$(cd "${1:-$here/../..}" && pwd)
base=$(mktemp -d); trap 'rm -rf "$base"' EXIT
work=$base
mkdir -p "$work"/{bin,built,repo/src,repo/t870/partition,source}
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
  # 平板的程序改成编译本机的。writer 要用测试版，它把普通文件当作分区，见 device.h
  # 每个场景用的都一样，所以只编译一次
  args=() out=${*: -1}; for a in "$@"; do [[ $a = --target=* ]] || args+=("$a"); done
  args[-1]=$FAKE/../built/${out##*/}
  [ -e "${args[-1]}" ] || "${args[@]}" -DHOST_TEST || exit
  exec cp "${args[-1]}" "$out"
fi
exec "$@"
W
printf '#!/bin/bash\necho "${*: -1}"\n' > "$work/bin/cygpath"
printf '#!/bin/bash\necho "不应当连接远程电脑" >&2; exit 9\n' > "$work/bin/ssh"
cat > "$work/bin/adb" <<'W'
#!/bin/bash
set -o pipefail   # adb shell 返回平板上最后一个命令的结果
local_paths() { sed -e "s#/tmp\([/; ]\)#$PAD_ROOT/tmp\1#g" -e "s#/dev/block/#$PAD_ROOT/dev/block/#g" -e "s#/sys/class/block#$PAD_ROOT/sys#g" -e "s#/proc/mounts#$PAD_ROOT/mounts#g" -e "s#/proc/self/mountinfo#$PAD_ROOT/mountinfo#g" -e "s#/proc/sys/vm/drop_caches#$PAD_ROOT/drop#g"; }
# 第 MOUNT_AT 次调用之前，有人要挂载 MOUNT。分区被独占时内核不让挂载；挂载成功后记下当时的内容
count=$(($(cat "$PAD_ROOT/count" 2>/dev/null || echo 0) + 1)); echo $count > "$PAD_ROOT/count"
# 从第 LOST_AT 次调用起连接断开：writer 的输入结束，它的 shell 收到 HUP，与 adbd 的做法相同；以后的调用都失败
if [ -n "${LOST_AT:-}" ] && [ $count -ge $LOST_AT ]; then
  if [ -e "$PAD_ROOT/link" ]; then read -r input shell < "$PAD_ROOT/link"; mv "$PAD_ROOT/link" "$PAD_ROOT/cut"; kill -HUP $shell; kill $input; fi 2>/dev/null
  echo "error: no devices/emulators found" >&2; exit 1
fi
# 第 OTHER_AT 次调用之前，别人从头到尾运行了一次，写 OTHER
if [ "${OTHER_AT:-}" = $count ]; then
  (unset OTHER_AT; cd / && bash "$FAKE_SCRIPT" $OTHER) > "$PAD_ROOT/other" 2>&1 < /dev/null && echo done > "$PAD_ROOT/other.done"
fi
if [ "${MOUNT_AT:-}" = $count ]; then
  device=$PAD_ROOT/dev/block/$MOUNT
  if flock -n "$device" true; then
    cp "$device" "$device.mounted"
    echo "30 1 259:${MOUNT#sda} / /mnt rw - apfs x rw" >> "$PAD_ROOT/mountinfo"
  else echo > "$PAD_ROOT/refused"; fi
fi
case $1 in
  devices) printf 'List of devices attached\nfake\trecovery\n' ;;
  push)
    # 传 writer 的时候分区表变了：那时已经核对过，还没有占住
    [ "${3##*/}" != writer ] || [ -z "${RENAMED:-}" ] || echo PARTNAME=userdata > "$PAD_ROOT/sys/$RENAMED/uevent"
    if [[ $3 = *.sh ]]; then local_paths < "$2" > "$PAD_ROOT$3"; else cp "$2" "$PAD_ROOT$3"; fi
    # 这时系统盘也已经检查过；它的第 CHANGED 块变了
    [ "${3##*/}" != writer ] || [ -z "${CHANGED:-}" ] || printf x | dd of="$SYSTEM" bs=4096 seek="$CHANGED" conv=notrunc status=none
    [ "${BAD_PUSH:-}" != "${3##*/}" ] || truncate -s -1 "$PAD_ROOT$3" ;;
  shell)
    shift
    if [ $# -gt 0 ]; then echo "$*" | local_paths > "$PAD_ROOT/script$$"; else local_paths > "$PAD_ROOT/script$$"; exec < /dev/null; fi
    export PATH=$PAD_ROOT/bin:$PATH
    case $* in
      # 平板上已经有同名的目录，里面是别人的文件
      *mkdir*) [ -z "${TAKEN:-}" ] || { taken=$PAD_ROOT/tmp/$(grep -o 'write-[^ ]*' <<< "$*" | head -1); mkdir "$taken"; echo mine > "$taken/file"; } ;;
      # 这条连接一直开着，经过一个 cat，这样才能从中间断开
      *./writer*)
        exec 3<&0
        sh "$PAD_ROOT/script$$" < <(echo $BASHPID > "$PAD_ROOT/input$$"; exec cat <&3) > >(exec sed -u "s#$PAD_ROOT##g") 2>&1 &
        until [ -s "$PAD_ROOT/input$$" ]; do sleep 0.01; done
        echo "$(cat "$PAD_ROOT/input$$") $!" > "$PAD_ROOT/link"
        wait $!; status=$?; rm -f "$PAD_ROOT/link"; exit $status ;;
    esac
    sh "$PAD_ROOT/script$$" 2>&1 | sed -u "s#$PAD_ROOT##g" ;;
  *) exit 9 ;;
esac
W
chmod +x "$work"/bin/*
export PATH=$work/bin:$PATH

fresh() { # 平板上的分区里都是旧内容，系统分区比需要的大一些
  rm -rf "$PAD_ROOT"; mkdir -p "$PAD_ROOT"/{tmp,bin,sys,dev/block/by-name}
  local n=36 name blocks
  while read -r name blocks; do
    yes "old data of $name" | head -c $((blocks * 4096)) > "$PAD_ROOT/dev/block/sda$n" || true
    ln -s "../sda$n" "$PAD_ROOT/dev/block/by-name/$name"
    mkdir -p "$PAD_ROOT/sys/sda$n/holders"; echo $((blocks * 8)) > "$PAD_ROOT/sys/sda$n/size"; echo "PARTNAME=$name" > "$PAD_ROOT/sys/sda$n/uevent"
    echo "259:$n" | tee "$PAD_ROOT/sys/sda$n/dev" > "$PAD_ROOT/sda$n.number"
    n=$((n + 1))
  done <<< $'ipados-os 300\nipados-systemos 288\nipados-hashes 80\nipados-data 6000'
  echo "tmpfs /tmp tmpfs rw 0 0" > "$PAD_ROOT/mounts"
  echo "20 1 0:18 / /tmp rw shared:2 - tmpfs tmpfs rw" > "$PAD_ROOT/mountinfo"
  # 设备文件的设备号，平板上由 stat 输出十六进制
  cat > "$PAD_ROOT/bin/stat" <<'W'
#!/bin/bash
IFS=: read -r major minor < "$PAD_ROOT/${3##*/}.number" && printf '0x%x 0x%x\n' "$major" "$minor"
W
  chmod +x "$PAD_ROOT/bin/stat"
  rm -rf "$work/old"; cp -r "$PAD_ROOT/dev" "$work/old"
}
run() { status=0; export FAKE_SCRIPT=$work/repo/src/partition/write-system.sh; (cd / && bash "$FAKE_SCRIPT" "$@") > "$work/out" 2>&1 < /dev/null || status=$?; }
expect() { # 说明，然后是要成立的命令
  local what=$1; shift
  if "$@"; then echo ok >> "$base/results"; return; fi
  echo failed >> "$base/results"
  { echo "失败：$what"; sed 's/^/    /' "$work/out" | tail -12; } >> "$base/failures"
}
# 在后台运行一组场景，用自己的平板、工作区和系统盘；最多同时六组
started=0
group() {
  while [ "$(jobs -rp | wc -l)" -ge 6 ]; do wait -n || true; done
  started=$((started + 1))
  (
    trap - EXIT
    work=$base/group$started PAD_ROOT=$base/group$started/pad
    mkdir "$work"; cp -r "$base/repo" "$work/"; cp --sparse=always "$SYSTEM" "$work/disk.img"
    SYSTEM=$work/disk.img
    rm -rf "$work/repo/t870/partition"; mkdir "$work/repo/t870/partition"
    "$@"
    echo "$1" >> "$base/finished"
    rm -rf "$work"
  ) &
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

choices() {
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
expect "--check 说明可以写入" says "^可以写入"
fresh; run --wipe
expect "不认识的参数" bad
expect "不认识的参数不写入" same 36 37 38 39
}

# 平板上现在的状态：只有读满了一块才能下结论
now() { # 给分区 $1 换上假的 dd，第 0 块按 $2 的方式读出
  cat > "$PAD_ROOT/bin/dd" <<W
#!/bin/bash
case "\$*" in "if=$PAD_ROOT/dev/block/by-name/$1 bs=4096 count=1") ;; *) exec $(command -v dd) "\$@" ;; esac
case $2 in
  short) head -c 128 "$PAD_ROOT/dev/block/by-name/$1"; echo "0+1 records in" >&2 ;;
  fails) echo "dd: I/O error" >&2; exit 1 ;;
  empty) echo "0+0 records in" >&2 ;;
esac
W
  chmod +x "$PAD_ROOT/bin/dd"
}
states() {
local name how
fresh; run --check
expect "全是另一版时说明" says "ipados-os ipados-systemos ipados-hashes 不是由这份系统盘写的"
expect "全是另一版时不是警告" bash -c '! grep -q 注意 "$1"' - "$work/out"
for name in ipados-os ipados-hashes ipados-data; do
  for how in short fails empty; do
    fresh; now $name $how; run --check
    expect "$name $how：仍然可以写入" ok
    expect "$name $how：说明不知道上次的状态" says "注意：读不出 $name，不知道上次有没有写完"
    expect "$name $how：不当成没有写完" bash -c '! grep -q 上次没有写完 "$1"' - "$work/out"
  done
done
fresh; run --check; LOST_AT=$(cat "$PAD_ROOT/count")   # 最后一次连接就是读状态
fresh; LOST_AT=$LOST_AT run --check
expect "连接断开时说明不知道" says "注意：读不出 ipados-os ipados-systemos ipados-hashes ipados-data，"
unset LOST_AT
fresh; run ipados-os
expect "只写一个系统分区后说明混有两版" says "注意：ipados-os 的第 0 块与这份系统盘相符，ipados-systemos ipados-hashes 是另一版"
run; expect "全部写过以后第 0 块都相符" says "三个系统分区的第 0 块都与这份系统盘相符"
printf x | dd of="$PAD_ROOT/dev/block/sda39" bs=4096 seek=1 conv=notrunc status=none; run --check
expect "数据分区用过以后不影响结论" says "三个系统分区的第 0 块都与这份系统盘相符"
dd if=/dev/zero of="$PAD_ROOT/dev/block/sda37" bs=4096 count=1 conv=notrunc status=none; run --check
expect "有一个没有写完" says "注意：ipados-systemos 上次没有写完"
expect "有一个没有写完时不说都相符" bash -c '! grep -q 三个系统分区 "$1"' - "$work/out"
}

# 任何一个目标或来源不对，整批都不写
refused() { # 说明，后面是写入的参数
  local what=$1; shift
  run "$@"
  expect "$what：停下" bad
  expect "$what：没有写入" same 36 37 38 39
}
mount_at() { # $1 来源 $2 设备号。两种挂载表都写
  echo "$1 /mnt f2fs rw 0 0" | sed "s#^/dev/block/#$PAD_ROOT/dev/block/#" >> "$PAD_ROOT/mounts"
  echo "30 1 $2 / /mnt rw - f2fs $1 rw" >> "$PAD_ROOT/mountinfo"
}
targets() {
fresh; mount_at /dev/block/sda39 259:39; refused "数据分区挂载着" --reset-data
fresh; mount_at /dev/block/by-name/ipados-data 259:39; refused "以 by-name 链接挂载着" --reset-data
fresh; mount_at /dev/root 259:37; refused "以认不出的名字挂载着"
fresh; rm "$PAD_ROOT/mounts" "$PAD_ROOT/mountinfo"; refused "读不出挂载表" --reset-data
fresh; : > "$PAD_ROOT/mounts"; : > "$PAD_ROOT/mountinfo"; refused "挂载表是空的"
for line in "garbage" "30 1 / /mnt rw - f2fs x rw" "30 1 259:36 / /mnt rw,nosuid" "30 1  259:36 / /mnt rw - f2fs x rw"; do
  fresh; echo "$line" >> "$PAD_ROOT/mountinfo"; refused "挂载表里有认不出的一行：$line"
done
fresh; printf '%s\n' "31 20 0:4 net:[4026532008] /run/netns/a rw shared:3 master:1 - nsfs nsfs rw" "32 20 0:30 / /mnt/a ro - tmpfs  rw,size=4k" >> "$PAD_ROOT/mountinfo"; run --check
expect "少见但有效的挂载表" ok
fresh; mkdir "$PAD_ROOT/sys/sda36/holders/dm-0"; refused "有映射设备占着"
fresh; rmdir "$PAD_ROOT/sys/sda36/holders"; refused "读不出映射设备"
fresh; echo 259:35 > "$PAD_ROOT/sda39.number"; refused "设备文件指向别的设备" --reset-data
fresh; ln -sfn ../sda35 "$PAD_ROOT/dev/block/by-name/ipados-data"; refused "名称指向别的分区" --reset-data
for blocks in 5999 6001 6100; do
  fresh; echo $((blocks * 8)) > "$PAD_ROOT/sys/sda39/size"; refused "数据分区是 $blocks 块，镜像是 6000 块" --reset-data
done
}

sources() {
fresh; RENAMED=sda38 run
expect "占住之前分区换了名称" bad
expect "占住之前分区换了名称时不写入" same 36 37 38 39
fresh; echo $((72 * 8)) > "$PAD_ROOT/sys/sda38/size"; run   # 校验数据 8 块，后面要留 65 块
expect "分区太小" bad
expect "分区太小时不写入" same 36 37 38 39
fresh; echo PARTNAME=userdata > "$PAD_ROOT/sys/sda37/uevent"; run
expect "分区名称不符" bad
expect "分区名称不符时不写入" same 36 37 38 39
cp "$SYSTEM" "$work/keep"
fresh; size=$(stat -c %s "$SYSTEM"); truncate -s $((size / 2)) "$SYSTEM"; run --reset-data
expect "系统盘被截断" bad
expect "系统盘被截断时不写入" same 36 37 38 39
truncate -s "$size" "$SYSTEM"; run --reset-data
expect "系统盘截断后又补长" bad
expect "系统盘截断后又补长时不写入" same 36 37 38 39
cp "$work/keep" "$SYSTEM"; printf x | dd of="$SYSTEM" bs=4096 seek=$((256 + 299)) conv=notrunc status=none; run
expect "系统分区的内容与校验数据不符" bad
expect "系统分区的内容不符时不写入" same 36 37 38 39
cp "$work/keep" "$SYSTEM"
}

# 在每一次连接平板之前都试一次：那时有人要挂载一个目标分区。只有两种结果是对的：
# 挂载成功，此后不再有任何写入，而且整批要么一个字节没写，要么已经全部写完；或者分区被独占着，挂载失败，写入正常完成
race() { # 第几次，被挂载的分区，然后是写入的参数
  local n=$1 device=$PAD_ROOT/dev/block/$2 what
  export MOUNT_AT=$1 MOUNT=$2; shift 2
  what="$*：第 $n 次连接前"
  fresh; run "$@"
  if [ ! -e "$device.mounted" ]; then
    expect "$what不能挂载 $MOUNT，写入正常完成" ok
    echo busy >> "$base/race.$*.$MOUNT"
  elif expect "$what挂载了 $MOUNT，此后不再写它" cmp -s "$device" "$device.mounted"; same 36 37 38 39; then
    expect "$what挂载了 $MOUNT，说明没有写入" bad
    echo untouched >> "$base/race.$*.$MOUNT"
  else
    expect "$what挂载了 $MOUNT，那时已经全部写完" ok
    expect "$what挂载了 $MOUNT，各个分区都完整" written $(for name in "$@"; do awk -v name="PARTNAME=$name" '$0 == name { print substr(FILENAME, length(FILENAME) - 8, 2) }' "$PAD_ROOT"/sys/sda3?/uevent; done)
  fi
}
races() { # 先数一共连接几次
  local device=$1 last n; shift
  fresh; run "$@"; last=$(cat "$PAD_ROOT/count")
  for ((n = 1; n <= last; n++)); do group race $n "$device" "$@"; done
}

faults() {
# 传输和写入途中出错
fresh; BAD_PUSH=chunk.bin run
expect "系统分区传输出错" bad
expect "第一段传输出错时不写入" same 36 37 38 39
fresh; BAD_PUSH=data.bin run ipados-data
expect "数据卷传输出错" bad
expect "数据卷传输出错时不清空" same 39
fresh; DISCARD_WRONG=fails run ipados-data
expect "丢弃失败" bad
expect "丢弃失败的数据分区不能使用" unfinished 39
run --check
expect "下次运行时说明上次没有写完" says "注意：ipados-data 上次没有写完"
expect "说明没有写完时仍然可以检查" ok
run ipados-data
expect "再运行一次后写完" written 39
expect "写完后不再提醒" bash -c '! grep -q 注意 "$1"' - "$work/out"
fresh; DISCARD_WRONG=ignored run ipados-data
expect "丢弃后读到的还是原来的内容" bad
expect "丢弃后读到原来的内容时，数据分区不能使用" unfinished 39
fresh; DISCARD_WRONG=dies run ipados-data
expect "丢弃后断开" bad
expect "丢弃后断开的数据分区不能使用" unfinished 39
fresh; DISCARD_WRONG=5000 run ipados-data
expect "没有清空干净，位置不在写入的范围里" bad
expect "没有清空干净的数据分区不能使用" unfinished 39
expect "没有清空干净时说明没有写完" says "没有写完：ipados-data"
fresh; WRITE_FAILS=2047 run ipados-data
expect "数据卷写到一半失败" bad
expect "数据卷写到一半失败时说明原因" says "第 2047 块起没有写成"
expect "写到一半的数据分区不能使用" unfinished 39
fresh; WRITE_FAILS=256 run ipados-os
expect "系统分区写到一半失败" bad
expect "写到一半的系统分区不能使用" unfinished 36
run ipados-os
expect "重新运行后完成" ok
expect "重新运行后内容完整" written 36
# 写入时没有报错，但是有一块没有真正写进去
for block in 0 200; do
  fresh; WRITE_LOST=$block run ipados-os
  expect "第 $block 块读回不一致" bad
done
expect "读回不一致的系统分区不能使用" unfinished 36
fresh; BAD_PUSH=writer run
expect "writer 传输出错" bad
expect "writer 传输出错时不写入" same 36 37 38 39
}

# 本机和平板的临时目录里都有别人的文件，名称和写入时用的一样。之后应当还是这些，一个不多，一个不少
others() {
  local name
  for name in writer verify first.bin head.bin chunk.bin data.bin runs system.txt zero zeros; do
    echo "other $name" | tee "$PAD_ROOT/tmp/$name" > "$work/repo/t870/partition/$name"
  done
  kept=$(listing)
}
listing() { (cd "$work" && find pad/tmp repo/t870/partition | sort && find pad/tmp repo/t870/partition -type f | sort | xargs sha256sum); }
tidy() { [ "$(listing)" = "$kept" ]; }
directories() {
fresh; others; run --reset-data
expect "有别人的临时文件时成功" ok
expect "有别人的临时文件时，写入的是自己的" written 36 37 38 39
expect "成功后只删除自己的临时文件" tidy
fresh; others; run --reset-data --check
expect "只检查时不留下文件" tidy
for fault in BAD_PUSH=writer BAD_PUSH=chunk.bin BAD_PUSH=runs WRITE_FAILS=2 WRITE_LOST=0 DISCARD_WRONG=dies; do
  fresh; others; export "$fault"; run ipados-os ipados-data; unset "${fault%=*}"
  expect "$fault：失败" bad
  expect "$fault：失败后只删除自己的临时文件" tidy
done
fresh; others; TAKEN=1 run --reset-data
expect "平板上已经有同名的目录：停下" bad
expect "平板上已经有同名的目录：没有写入" same 36 37 38 39
expect "平板上已经有同名的目录：说明原因" says "File exists，没有写入"
expect "平板上已经有同名的目录：不动里面的文件" grep -q mine "$PAD_ROOT"/tmp/write-*/file
rm -rf "$PAD_ROOT"/tmp/write-*
expect "平板上已经有同名的目录：没有别的改动" tidy
cp "$SYSTEM" "$work/keep"
fresh; CHANGED=256 run ipados-os   # 第 0 块，分区的摘要不包括它
expect "检查之后系统盘的第 0 块变了" bad
expect "检查之后系统盘的第 0 块变了，不写入" same 36
cp "$work/keep" "$SYSTEM"
}

# 在每一次连接平板之前，另一次运行从头到尾写完另一个分区：两边都要成功，内容都要对
together() { # 第几次
  local what="第 $1 次连接前另一次运行写完"
  fresh; OTHER_AT=$1 OTHER=ipados-systemos run ipados-os
  expect "$what：自己成功" ok
  expect "$what：另一次也成功" [ -e "$PAD_ROOT/other.done" ]
  expect "$what：两个分区都完整" written 36 37
  expect "$what：没有留下临时文件" [ -z "$(ls -A "$PAD_ROOT/tmp" "$work/repo/t870/partition" | grep write-)" ]
}
# 从每一次连接起断开，以后都连不上
lost() { # 第几次
  local what="第 $1 次连接起断开" n
  fresh; others; LOST_AT=$1 run ipados-os ipados-data
  if ok; then expect "$what：已经写完" written 36 39
  else
    for n in 36 39; do
      if unfinished $n; then expect "$what：说明没有写完" says "没有写完：$(awk -F= '{ print $2 }' "$PAD_ROOT/sys/sda$n/uevent")"
      else expect "$what：分区 $n 没有动过，或者已经写完" eval "same $n || written $n"; fi
    done
  fi
  # writer 还在运行时断开，它的目录由平板自己删除，可能比脚本结束稍晚。别的时候只能说明
  for ((n = 0; n < 40; n++)); do tidy && break; [ -e "$PAD_ROOT/cut" ] || break; sleep 0.05; done
  if tidy; then expect "$what：没有留下临时文件" true
  else
    expect "$what：说明平板上留下了什么" says "平板没有回答，它的内存盘里可能还有 /tmp/write-"
    expect "$what：这时 writer 没有在运行" [ ! -e "$PAD_ROOT/cut" ]
    rm -rf "$PAD_ROOT"/tmp/write-*
    expect "$what：没有留下别的文件" tidy
  fi
}
every() { # 对每一次连接都运行一次 $1，后面是写入的参数
  local scene=$1 last n; shift
  fresh; run "$@"; last=$(cat "$PAD_ROOT/count")
  for ((n = 1; n <= last; n++)); do group $scene $n; done
}

programs() {
# writer.c 本身。正式的版本不接受普通文件；测试版里每一种不对的命令都在写入之前拒绝
clang -nostdlib -static -ffreestanding -fuse-ld=lld -O2 -Wall -Wextra -Werror "$src/partition/writer.c" -o "$work/writer"
clang -nostdlib -static -ffreestanding -fuse-ld=lld -O2 -Wall -Wextra -Werror -DHOST_TEST "$src/partition/writer.c" -o "$work/test-writer"
yes old | head -c 40960 > "$work/plain" || true; cp "$work/plain" "$work/plain.keep"; head -c 8192 /dev/zero > "$work/two"
say() { # 程序，要输入的命令，然后是参数
  local program=$1 input=$2; shift 2
  status=0; printf "$input" | (cd "$work"; "$work/$program" "$@") > "$work/out" 2>&1 || status=$?
}
kept() { bad && cmp -s "$work/plain" "$work/plain.keep"; }
say writer 'write 0 0 0 1 two\n' plain 10; expect "writer：不是块设备" kept
expect "writer：没有说可以开始" bash -c '! grep -q ready "$1"' - "$work/out"
for arguments in "" "plain" "plain 0" "plain 1x" "plain 11" "plain 10 none" "plain 10 none 1" "plain 10 plain 10"; do
  say test-writer 'write 0 0 0 1 two\n' $arguments; expect "writer：参数是 $arguments" kept
  expect "writer：参数是 $arguments，没有说可以开始" bash -c '! grep -q ready "$1"' - "$work/out"
done
for order in 'write 0 0 0 1\n' 'write 0 0 0 0 two\n' 'write 0 0 9 2 two\n' 'write 0 0 10 1 two\n' 'write 1 0 0 1 two\n' 'write 0 0 0 1 none\n' 'write 0 2 0 1 two\n' \
             'write 0 x 0 1 two\n' 'write 0 0 18446744073709551615 2 two\n' 'discard 0 10\n' 'discard 0\n' 'flush\n' 'flush 1\n' 'erase 0 0\n' '\n' 'write 0 0 0 1 two'; do
  say test-writer "$order" plain 10; expect "writer：命令是 $order" kept
done
say test-writer 'write 0 1 3 1 two\nflush 0\n' plain 10; expect "writer：正常写入" ok
expect "writer：只改了一块" cmp -s "$work/plain" <(head -c 12288 "$work/plain.keep"; head -c 4096 /dev/zero; tail -c +16385 "$work/plain.keep")
expect "writer：依次回答" cmp -s "$work/out" <(printf 'ready\ndone\n')
}

fresh; run --check   # 先编译好两个程序
rm -f "$base/built/writer"; run --reset-data --check
expect "只检查时成功" ok
for name in choices states targets sources faults directories programs; do group "$name"; done
races sda36 ipados-os ipados-hashes
races sda38 ipados-os ipados-hashes
races sda39 ipados-data
every together ipados-os
every lost ipados-os ipados-data
wait || true
for name in "ipados-os ipados-hashes.sda36" "ipados-os ipados-hashes.sda38" ipados-data.sda39; do
  expect "$name：有过占住之前就挂载的时候，也有过独占着不能挂载的时候" [ "$(sort -u "$base/race.$name" | paste -sd' ')" = "busy untouched" ]
done
expect "每一组都运行完" [ "$(wc -l < "$base/finished")" = $started ]
[ ! -e "$base/failures" ] || cat "$base/failures"
failed=$(grep -c failed "$base/results" || true)
echo "write-system.sh：$(wc -l < "$base/results") 项，$failed 项失败"
[ "$failed" = 0 ]
