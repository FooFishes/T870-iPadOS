#!/usr/bin/env bash
# 把 make-disk.py 生成的系统盘里的 iPadOS 分区写进平板。平板在 TWRP，分区已经按 plan.py 建好。
#   write-system.sh                 只更新三个系统分区，数据分区 ipados-data 不动
#   write-system.sh --reset-data    首次安装：系统分区，再清空并重写 ipados-data，里面原有的数据全部丢失
#   write-system.sh 分区名…         只写指定的分区；写 ipados-data 就是把 iPadOS 恢复成首次启动的状态
# 再加 --check 时只做写入前的检查，列出要写什么，然后停下。
# 每个分区都先把第 0 块清零，写完并整个读回核对之后才写第 0 块。中途退出的分区因此不会被当成可用的，重新运行即可；
# 每次运行结束时会列出这样的分区。
# 环境变量：SYSTEM 为 WSL 里的系统盘，WORK 为 WSL 里的工作目录（默认 ~/unixnu），其余见 src/remote/pad.sh
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
export MSYS_NO_PATHCONV=1
CHUNK=${CHUNK:-131072}   # 每段 512 MiB
KEEP=512                 # 数据分区开头不丢弃、直接写 0 的块数
PACK=t870/partition      # 临时文件，Windows 和 WSL 都能读写
ALL=(ipados-os ipados-systemos ipados-hashes ipados-data)
linux() { wsl -d Ubuntu-26.04 -- "$@" 2> >(grep -av localhost >&2 || true); }
pad() { bash src/remote/pad.sh "$@"; }

asked=" " reset= check=
for argument in "$@"; do
  case $argument in
    --reset-data) reset=1 ;;
    --check) check=1 ;;
    ipados-os | ipados-systemos | ipados-hashes | ipados-data) asked+="$argument " ;;
    *) sed -n '2,9s/^# \{0,1\}//p' "$0"; exit 2 ;;
  esac
done
[ "$asked" != " " ] || asked=" ipados-os ipados-systemos ipados-hashes "
[ -z "$reset" ] || asked+="ipados-data "
names=()
for name in "${ALL[@]}"; do [[ $asked != *" $name "* ]] || names+=("$name"); done

SYSTEM=${SYSTEM:-${WORK:-$(linux printenv HOME | tr -d '\r')/unixnu}/boot/system.img}
mkdir -p "$PACK"

# 第一步：只读检查。系统盘完整、平板上的分区都对，才开始写
echo "检查系统盘 $SYSTEM"
linux python3 src/partition/image.py check "$SYSTEM" "${names[@]}" > "$PACK/system.txt" || { echo "系统盘不能用，没有写入"; exit 1; }

# 平板上名为 $1 的分区，块数要 $2（-ge 或 -eq）$3。输出设备路径，不能写时输出原因。
# 名称、设备文件和内核里的分区要是同一个，而且没有人在用。挂载按设备号查，来源写成哪个链接都一样；有一样读不出来，或者
# 挂载表里有一行认不出，就不写
target() {
  pad shell <<T | tr -d '\r' | tail -1
no() { echo "\$*"; exit; }
node=\$(readlink -f /dev/block/by-name/$1) || no 找不到这个分区
at=/sys/class/block/\${node##*/}
case \$node in /dev/block/sda3[6-9]) ;; *) no "\$node 不是 iPadOS 的分区" ;; esac
grep -q "^PARTNAME=$1\$" \$at/uevent || no "\$node 的名称不同"
number=\$(cat \$at/dev) && [ -n "\$number" ] || no "读不出 \$node 的设备号"
[ "\$(printf '%d:%d' \$(stat -c '0x%t 0x%T' \$node))" = "\$number" ] || no "\$node 不是设备 \$number"
mounts=\$(cat /proc/self/mountinfo) && [ -n "\$mounts" ] || no 读不出挂载表
line='^[0-9]+ [0-9]+ [0-9]+:[0-9]+ [^ ]+ /[^ ]* [^ ]+( [^ ]+)* - [^ ]+ [^ ]* [^ ]+\$'
[ "\$(printf '%s\n' "\$mounts" | grep -cE "\$line")" -eq "\$(printf '%s\n' "\$mounts" | wc -l)" ] || no 挂载表里有认不出的内容
[ "\$(printf '%s\n' "\$mounts" | grep -c "^[0-9]* [0-9]* \$number ")" = 0 ] || no "\$node 还挂载着"
held=\$(ls \$at/holders) || no "读不出谁在使用 \$node"
[ -z "\$held" ] || no "\$held 正在使用 \$node"
blocks=\$((\$(cat \$at/size) / 8))
[ "\$blocks" $2 $3 ] || no "\$node 有 \$blocks 块，需要 $3 块"
echo \$node
T
}

plan=()
for name in "${names[@]}"; do
  read -r _ first blocks room want < <(grep "^$name " "$PACK/system.txt") || { echo "系统盘里没有 $name，没有写入"; exit 1; }
  # 数据分区要和数据卷一样大，这样读回时才核对了整个分区。其他分区可以大一些：
  # ipados-hashes 只写校验数据，room 里还包括后面要留给重启记录和菜单默认项的块
  if [ "$name" = ipados-data ]; then compare=-eq; else compare=-ge; fi
  device=$(target "$name" $compare "$room")
  [[ $device = /dev/block/sda3[6-9] ]] || { echo "$name：${device:-平板没有回答}，没有写入"; exit 1; }
  [[ " ${plan[*]-} " != *" $device "* ]] || { echo "两个分区名指向同一个设备 $device，没有写入"; exit 1; }
  plan+=("$name $device $first $blocks $compare $room $want")
done

# 数据卷在清空之前打包好，并且重放核对过
if [[ " ${names[*]} " = *" ipados-data "* ]]; then
  for program in discard verify; do
    linux clang --target=aarch64-linux-gnu -nostdlib -static -ffreestanding -fuse-ld=lld -O2 "src/partition/$program.c" -o "$PACK/$program"
  done
  linux python3 src/partition/image.py pack "$SYSTEM" "$PACK" || { echo "数据卷没有打包成功，没有写入"; exit 1; }
fi

echo "将写入平板："
for line in "${plan[@]}"; do
  read -r name device _ blocks _ _ _ <<< "$line"
  if [ "$name" = ipados-data ]; then what="清空后重写，原有的数据全部丢失"; else what="覆盖"; fi
  echo "  $name -> $device，$blocks 块，$what"
done
[[ " ${names[*]} " = *" ipados-data "* ]] || echo "  ipados-data 不动"

# 第 0 块全是 0 的分区没有写完。这个状态在闪存里，断电、换电脑以后还在
remind() {
  local left
  left=$(pad shell <<T | tr -d '\r' | paste -sd' ' -
dd if=/dev/zero of=/tmp/zero bs=4096 count=1 2>/dev/null
for name in ${ALL[*]}; do
  dd if=/dev/block/by-name/\$name bs=4096 count=1 2>/dev/null | cmp -s - /tmp/zero && echo \$name
done
exit 0
T
  ) || left=
  [ -z "$left" ] || echo "注意：$left 上次没有写完，写好之前 iPadOS 不能启动"
}
[ -z "$check" ] || { remind; echo "检查通过，没有写入"; exit 0; }

# 把文件传到平板的内存盘并核对。不用 adb exec-in：经过隧道时它会丢数据，却仍然返回成功
send() { # $1 本机文件 $2 平板上的文件
  local sum
  sum=$(sha256sum < "$1" | cut -d' ' -f1) && [ -s "$1" ] || { echo "读不出 $1"; return 1; }
  pad push "$(cygpath -m "$1")" "$2" < /dev/null > /dev/null
  [ "$(pad shell "sha256sum < $2 | cut -d' ' -f1" < /dev/null | tr -d '\r')" = "$sum" ] || { echo "传输出错：$1"; return 1; }
}

# 核对过其余部分之后，写第 0 块并读回
finish() { # $1 设备。第 0 块在平板的 /tmp/head.bin
  local result
  result=$(pad shell <<T | tr -d '\r' | tail -1
dd if=/tmp/head.bin of=$1 bs=4096 count=1 conv=notrunc,fsync 2>/tmp/dd.log || { tail -1 /tmp/dd.log; exit; }
sync; echo 3 > /proc/sys/vm/drop_caches
dd if=$1 bs=4096 count=1 2>/dev/null | cmp - /tmp/head.bin && echo 已完成 || echo 第 0 块读回不一致
rm -f /tmp/head.bin
T
  )
  [ "$result" = 已完成 ] || { echo "$result"; return 1; }
}

write_system() { # $1 名称 $2 设备 $3 起始块 $4 块数 $5 摘要
  local chunk=$PACK/chunk.bin at count result got
  for ((at = 0; at < $4; at += CHUNK)); do
    count=$(($4 - at < CHUNK ? $4 - at : CHUNK))
    linux dd if="$SYSTEM" of="$chunk" bs=4096 skip=$(($3 + at)) count=$count status=none &&
      [ "$(stat -c %s "$chunk")" = $((count * 4096)) ] || { echo "第 $at 块起没有从系统盘读满"; return 1; }
    if [ $at = 0 ]; then
      head -c 4096 "$chunk" > "$PACK/first.bin"
      send "$PACK/first.bin" /tmp/head.bin || return 1
    fi
    send "$chunk" /tmp/chunk.bin || return 1
    # 第一段：先清零第 0 块，再从第 1 块写起
    unfinished=$1
    result=$(pad shell <<T | tr -d '\r' | tail -1
from=0
if [ $at = 0 ]; then
  from=1
  dd if=/dev/zero of=$2 bs=4096 count=1 conv=notrunc,fsync 2>/tmp/dd.log || { tail -1 /tmp/dd.log; exit; }
fi
dd if=/tmp/chunk.bin of=$2 bs=4096 skip=\$from seek=\$(($at + from)) conv=notrunc,fsync 2>/tmp/dd.log && echo 已写入 || tail -1 /tmp/dd.log
rm -f /tmp/chunk.bin
T
    )
    [ "$result" = 已写入 ] || { echo "第 $at 块：$result"; return 1; }
    echo "$1：$(((at + count) * 100 / $4))%，$((SECONDS - start)) 秒"
  done
  rm -f "$chunk" "$PACK/first.bin"
  # 摘要由 image.py 读满系统盘算出，平板上少读或读错都不会相同
  got=$(pad shell "sync; echo 3 > /proc/sys/vm/drop_caches; dd if=$2 bs=4096 count=$4 2>/dev/null | sha256sum | cut -d' ' -f1" < /dev/null | tr -d '\r')
  [ "$got" = "$5" ] || { echo "读回不一致"; return 1; }
  finish "$2"
}

write_data() { # $1 设备 $2 块数
  local f result
  for f in discard verify head.bin data.bin runs; do send "$PACK/$f" "/tmp/$f" || return 1; done
  echo "清空并重写 ipados-data，之后整个分区读一遍，要等几分钟"
  # 丢弃以后读到什么由闪存决定，也可能还是原来的内容，所以不能靠它标记“没有写完”：开头几块先写 0 并读回，不丢弃。
  # 其余部分丢弃后应当全为 0；verify 连没有写入的地方一起核对，不靠抽查
  unfinished=ipados-data
  result=$(pad shell <<T | tr -d '\r'
cd /tmp && chmod 755 discard verify
dd if=/dev/zero of=zeros bs=4096 count=$KEEP 2>/tmp/dd.log && dd if=zeros of=$1 bs=4096 conv=notrunc,fsync 2>/tmp/dd.log || { echo "开头没有清零"; exit; }
sync; echo 3 > /proc/sys/vm/drop_caches
dd if=$1 bs=4096 count=$KEEP 2>/dev/null | cmp - zeros || { echo "开头清零后读回不一致"; exit; }
./discard $1 $2 $KEEP || { echo "丢弃失败 \$?"; exit; }
at=0
while read -r to count; do
  dd if=data.bin of=$1 bs=4096 skip=\$at seek=\$to count=\$count conv=notrunc 2>/tmp/dd.log || { echo "第 \$to 块没有写成"; exit; }
  at=\$((at + count))
done < runs
sync; echo 3 > /proc/sys/vm/drop_caches
./verify $1 $2 data.bin runs && echo 数据一致
rm -f discard verify data.bin runs zeros
T
  )
  echo "$result"
  [[ $result = *数据一致 ]] || return 1
  finish "$1"
}

unfinished=
trap '[ -z "$unfinished" ] || echo "没有写完：$unfinished 还不能使用，解决问题后重新运行"' EXIT
for line in "${plan[@]}"; do
  read -r name device first blocks compare room want <<< "$line"
  start=$SECONDS
  # 前面的分区可能写了几分钟，动手之前再确认一次
  now=$(target "$name" "$compare" "$room")
  [ "$now" = "$device" ] || { echo "$name：$now，没有写入"; exit 1; }
  if [ "$name" = ipados-data ]; then
    write_data "$device" "$blocks" || exit 1
  else
    write_system "$name" "$device" "$first" "$blocks" "$want" || exit 1
  fi
  unfinished=
  echo "$name -> $device：$blocks 块，已写入并校验，$((SECONDS - start)) 秒"
done
remind
