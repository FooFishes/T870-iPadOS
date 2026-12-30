#!/usr/bin/env bash
# 把 make-disk.py 生成的系统盘里的 iPadOS 分区写进平板。平板在 TWRP，分区已经按 plan.py 建好。
#   write-system.sh                 只更新三个系统分区，数据分区 ipados-data 不动
#   write-system.sh --reset-data    首次安装：系统分区，再清空并重写 ipados-data，里面原有的数据全部丢失
#   write-system.sh 分区名…         只写指定的分区；写 ipados-data 就是把 iPadOS 恢复成首次启动的状态
# 再加 --check 时只做写入前的检查，列出要写什么，然后停下。返回 0 表示可以写入，不表示平板上现在的 iPadOS 完整。
# 每个分区都先把第 0 块清零，写完并整个读回核对之后才写第 0 块。中途退出的分区因此不会被当成可用的，重新运行即可；
# 每次运行结束时会说明平板上四个分区的状态：没有写完、读不出来、第 0 块与这份系统盘是否相符。
# 平板上由 writer 独占全部目标，从第一次改动之前到最后一次读回之后；有一个占不住就一个字节也不写。
# 临时文件放在这次运行自己的目录里，本机和平板各一个，结束时删除，所以几次运行可以同时进行。
# 环境变量：SYSTEM 为 WSL 里的系统盘，WORK 为 WSL 里的工作目录（默认 ~/unixnu），其余见 src/remote/pad.sh
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
export MSYS_NO_PATHCONV=1
CHUNK=${CHUNK:-131072}   # 每段 512 MiB
KEEP=512                 # 数据分区开头不丢弃、直接写 0 的块数
ALL=(ipados-os ipados-systemos ipados-hashes ipados-data)
linux() { wsl -d Ubuntu-26.04 -- "$@" 2> >(grep -av localhost >&2 || true); }
pad() { bash src/remote/pad.sh "$@"; }

asked=" " reset= check=
for argument in "$@"; do
  case $argument in
    --reset-data) reset=1 ;;
    --check) check=1 ;;
    ipados-os | ipados-systemos | ipados-hashes | ipados-data) asked+="$argument " ;;
    *) sed -n '2,12s/^# \{0,1\}//p' "$0"; exit 2 ;;
  esac
done
[ "$asked" != " " ] || asked=" ipados-os ipados-systemos ipados-hashes "
[ -z "$reset" ] || asked+="ipados-data "
names=()
for name in "${ALL[@]}"; do [[ $asked != *" $name "* ]] || names+=("$name"); done

SYSTEM=${SYSTEM:-${WORK:-$(linux printenv HOME | tr -d '\r')/unixnu}/boot/system.img}
# 每次运行自己的目录，名称不会与已有的重复。放在这里 Windows 和 WSL 都能读写；平板上的同名，在内存盘里
mkdir -p t870/partition
PACK=$(mktemp -d t870/partition/write-XXXXXXXXXX) || { echo "不能建立临时目录，没有写入"; exit 1; }
there=/tmp/${PACK##*/} made= unfinished=
clean() { # 只删除自己建的
  [ -z "$unfinished" ] || echo "没有写完：$unfinished 还不能使用，解决问题后重新运行"
  rm -rf "$PACK" || echo "没有删掉临时目录 $PACK"
  [ -z "$made" ] || [ "$(pad shell "rm -rf $there; [ -e $there ] || echo 已删除" < /dev/null 2> /dev/null | tr -d '\r')" = 已删除 ] ||
    echo "平板没有回答，它的内存盘里可能还有 $there，重启平板后就没有了"
}
trap clean EXIT

# 第一步：只读检查。系统盘完整、平板上的分区都对，才开始写。数据卷也在这里打包好并重放核对过，和系统分区来自同一版；
# 系统分区写的时候再读一次系统盘，每一块都要和这时的摘要相同
echo "检查系统盘 $SYSTEM"
linux python3 src/partition/image.py "$SYSTEM" "$PACK" "${names[@]}" > "$PACK/system.txt" || { echo "系统盘不能用，没有写入"; exit 1; }
declare -A version=()
while read -r _ name head; do version[$name]=$head; done < <(grep '^version ' "$PACK/system.txt")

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
  read -r _ first blocks room want head < <(grep "^$name " "$PACK/system.txt") || { echo "系统盘里没有 $name，没有写入"; exit 1; }
  # 数据分区要和数据卷一样大，这样读回时才核对了整个分区。其他分区可以大一些：
  # ipados-hashes 只写校验数据，room 里还包括后面要留给重启记录和菜单默认项的块
  if [ "$name" = ipados-data ]; then compare=-eq; else compare=-ge; fi
  device=$(target "$name" $compare "$room")
  [[ $device = /dev/block/sda3[6-9] ]] || { echo "$name：${device:-平板没有回答}，没有写入"; exit 1; }
  [[ " ${plan[*]-} " != *" $device "* ]] || { echo "两个分区名指向同一个设备 $device，没有写入"; exit 1; }
  plan+=("$name $device $first $blocks $compare $room $want $head")
done

build() { linux clang --target=aarch64-linux-gnu -nostdlib -static -ffreestanding -fuse-ld=lld -O2 "src/partition/$1.c" -o "$PACK/$1"; }
build writer
[[ " ${names[*]} " != *" ipados-data "* ]] || build verify

echo "将写入平板："
for line in "${plan[@]}"; do
  read -r name device _ blocks _ <<< "$line"
  if [ "$name" = ipados-data ]; then what="清空后重写，原有的数据全部丢失"; else what="覆盖"; fi
  echo "  $name -> $device，$blocks 块，$what"
done
[[ " ${names[*]} " = *" ipados-data "* ]] || echo "  ipados-data 不动"

# 平板上四个分区现在的状态。第 0 块最后才写，所以它是 0 就是没有写完，和系统盘的不同就一定是另一版。
# 相同只说明第 0 块相符：两份系统盘可能只有后面的内容不同。写入时每个分区都全部读回核对过；混了两版时，平板上的驱动读到不符的块会报错。
# 这个状态在闪存里，断电、换电脑以后还在。读满了 4096 字节才算数，否则说读不出来，不当成完整
remind() {
  local name sum zero left= unknown= same= other=
  local -A now=()
  zero=$(head -c 4096 /dev/zero | sha256sum | cut -d' ' -f1)
  while read -r name sum; do now[$name]=$sum; done < <(pad shell <<T | tr -d '\r'
for name in ${ALL[*]}; do
  said=\$({ dd if=/dev/block/by-name/\$name bs=4096 count=1 | sha256sum; } 2>&1)
  case \$said in *"1+0 records in"*) echo "\$name \$(echo "\$said" | grep -o '[0-9a-f]\{64\}')" ;; esac
done
T
  )
  for name in "${ALL[@]}"; do
    sum=${now[$name]:-}
    if [[ ! $sum =~ ^[0-9a-f]{64}$ ]]; then unknown+=" $name"
    elif [ "$sum" = "$zero" ]; then left+=" $name"
    elif [ $name = ipados-data ]; then :     # 用过以后和系统盘不同是正常的
    elif [ "$sum" = "${version[$name]}" ]; then same+=" $name"
    else other+=" $name"; fi
  done
  left=${left# } unknown=${unknown# } same=${same# } other=${other# }
  [ -z "$left" ] || echo "注意：$left 上次没有写完，写好之前 iPadOS 不能启动"
  [ -z "$unknown" ] || echo "注意：读不出 $unknown，不知道上次有没有写完"
  if [ -n "$same" ] && [ -n "$other" ]; then echo "注意：$same 的第 0 块与这份系统盘相符，$other 是另一版。混在一起时 iPadOS 不能启动，不带分区名重新运行一次"
  elif [ -n "$other" ]; then echo "平板上的 $other 不是由这份系统盘写的"
  elif [ -z "$left$unknown" ]; then echo "三个系统分区的第 0 块都与这份系统盘相符，后面的内容这里没有比较"; fi
}
[ -z "$check" ] || { remind; echo "可以写入。只做了检查，没有写入"; exit 0; }

# 把文件传到平板上自己的目录并核对。不用 adb exec-in：经过隧道时它会丢数据，却仍然返回成功
send() { # $1 本机文件 $2 平板上的名称
  local sum
  sum=$(sha256sum < "$1" | cut -d' ' -f1) && [ -s "$1" ] || { echo "读不出 $1"; return 1; }
  pad push "$(cygpath -m "$1")" "$there/$2" < /dev/null > /dev/null
  [ "$(pad shell "sha256sum < $there/$2 | cut -d' ' -f1" < /dev/null | tr -d '\r')" = "$sum" ] || { echo "传输出错：$1"; return 1; }
}

# writer 和这里之间是一条一直开着的连接。这个脚本退出或者连接断开时，writer 的输入结束，它随之退出，分区也就放开了。
# 连接断开以后这里删不了平板上的目录，所以由平板的 shell 在 writer 退出后删除；adb 那时只给 shell 发 HUP，不能因此提前结束
claim() { # 依次是每个设备和它要写的块数
  coproc WRITER { pad shell "trap : HUP; cd $there && chmod 755 writer && ./writer $*; cd /; rm -rf $there"; }
  [ -n "${WRITER[0]:-}" ] || { echo "没有启动 writer"; return 1; }
  # 换成自己的描述符：writer 一退出，bash 就会关掉 WRITER 里的两个，来不及读它说的原因
  writer=$WRITER_PID
  exec {from}<&"${WRITER[0]}"- {to}>&"${WRITER[1]}"-
  answer ready
}
# 在子 shell 里写：writer 已经退出时，SIGPIPE 不会结束这个脚本。为什么退出由下一次 answer 说明
order() { (printf '%s\n' "$*" >&"$to") 2> /dev/null || true; }
answer() { # $1 应有的回答
  local line=
  IFS= read -r line <&"$from" || true
  line=${line%$'\r'}
  [ "$line" = "$1" ] || { echo "${line:-平板上的 writer 没有回答，连接可能断了}"; return 1; }
}
flush() { order flush "$1"; answer done; }   # 之前的命令都成功，而且已经写进闪存
fresh="sync; echo 3 > /proc/sys/vm/drop_caches"   # 丢掉缓存，之后读到的才是闪存里的内容

# 核对过其余部分之后，写第 0 块并读回
finish() { # $1 第几个 $2 设备。第 0 块在平板的 head.bin
  local result
  order write "$1" 0 0 1 head.bin
  flush "$1" || return 1
  result=$(pad shell "$fresh; dd if=$2 bs=4096 count=1 2>/dev/null | cmp - $there/head.bin && echo 已完成" < /dev/null | tr -d '\r')
  [ "$result" = 已完成 ] || { echo "第 0 块读回不一致"; return 1; }
}

write_system() { # $1 第几个 $2 名称 $3 设备 $4 起始块 $5 块数 $6 摘要 $7 第 0 块的摘要
  local chunk=$PACK/chunk.bin at count skip got
  for ((at = 0; at < $5; at += CHUNK)); do
    count=$(($5 - at < CHUNK ? $5 - at : CHUNK))
    linux dd if="$SYSTEM" of="$chunk" bs=4096 skip=$(($4 + at)) count=$count status=none &&
      [ "$(stat -c %s "$chunk")" = $((count * 4096)) ] || { echo "第 $at 块起没有从系统盘读满"; return 1; }
    if [ $at = 0 ]; then
      head -c 4096 "$chunk" > "$PACK/first.bin"
      # $6 不包括第 0 块，所以单独核对：它也要是开始时检查过的那一版
      [ "$(sha256sum < "$PACK/first.bin" | cut -d' ' -f1)" = "$7" ] || { echo "系统盘在检查之后变了"; return 1; }
      send "$PACK/first.bin" head.bin || return 1
    fi
    send "$chunk" chunk.bin || return 1
    # 第一段：先清零第 0 块，再从第 1 块写起
    unfinished=$2 skip=0
    if [ $at = 0 ]; then
      skip=1
      order write "$1" 0 0 1 /dev/zero
      flush "$1" || return 1
    fi
    order write "$1" $skip $((at + skip)) $((count - skip)) chunk.bin
    flush "$1" || return 1
    echo "$2：$(((at + count) * 100 / $5))%，$((SECONDS - start)) 秒"
  done
  rm -f "$chunk"
  # 摘要由 image.py 读满系统盘算出，平板上少读或读错都不会相同
  got=$(pad shell "rm -f $there/chunk.bin; $fresh; dd if=$3 bs=4096 count=$5 2>/dev/null | sha256sum | cut -d' ' -f1" < /dev/null | tr -d '\r')
  [ "$got" = "$6" ] || { echo "读回不一致"; return 1; }
  finish "$1" "$3"
}

write_data() { # $1 第几个 $2 设备 $3 块数
  local f at=0 result
  for f in verify head.bin data.bin runs; do send "$PACK/$f" "$f" || return 1; done
  echo "清空并重写 ipados-data，之后整个分区读一遍，要等几分钟"
  # 丢弃以后读到什么由闪存决定，也可能还是原来的内容，所以不能靠它标记“没有写完”：开头几块先写 0 并读回，不丢弃。
  # 其余部分丢弃后应当全为 0；verify 连没有写入的地方一起核对，不靠抽查
  unfinished=ipados-data
  order write "$1" 0 0 "$KEEP" /dev/zero
  flush "$1" || return 1
  result=$(pad shell "$fresh; cd $there && dd if=/dev/zero of=zeros bs=4096 count=$KEEP 2>/dev/null && dd if=$2 bs=4096 count=$KEEP 2>/dev/null | cmp - zeros && echo 已清零" < /dev/null | tr -d '\r')
  [ "$result" = 已清零 ] || { echo "开头清零后读回不一致"; return 1; }
  order discard "$1" "$KEEP"
  flush "$1" || return 1
  (while read -r to_block count; do
    echo "write $1 $at $to_block $count data.bin"
    at=$((at + count))
  done < "$PACK/runs" >&"$to") 2> /dev/null || true
  flush "$1" || return 1
  result=$(pad shell "$fresh; cd $there && chmod 755 verify && ./verify $2 $3 data.bin runs && echo 数据一致" < /dev/null | tr -d '\r')
  echo "$result"
  [[ $result = *数据一致 ]] || return 1
  finish "$1" "$2"
}

# 已经有这个目录时 mkdir 失败，那是别人的
result=$(pad shell "mkdir $there 2>&1 && echo 已建立" < /dev/null | tr -d '\r') || true
[ "$result" = 已建立 ] || { echo "${result:-平板没有回答}，没有写入"; exit 1; }
made=1
send "$PACK/writer" writer || exit 1
targets=()
for line in "${plan[@]}"; do
  read -r _ device _ blocks _ <<< "$line"
  targets+=("$device" "$blocks")
done
claim "${targets[@]}" || { echo "没有写入"; exit 1; }
# 占住以后分区表和挂载都不能再变。这时再核对一次，占住的就是检查过的那几个
for line in "${plan[@]}"; do
  read -r name device _ _ compare room _ <<< "$line"
  now=$(target "$name" "$compare" "$room")
  [ "$now" = "$device" ] || { echo "$name：$now，没有写入"; exit 1; }
done
for n in "${!plan[@]}"; do
  read -r name device first blocks _ _ want head <<< "${plan[$n]}"
  start=$SECONDS
  if [ "$name" = ipados-data ]; then
    write_data "$n" "$device" "$blocks" || exit 1
  else
    write_system "$n" "$name" "$device" "$first" "$blocks" "$want" "$head" || exit 1
  fi
  unfinished=
  echo "$name -> $device：$blocks 块，已写入并校验，$((SECONDS - start)) 秒"
done
# 还能回答，说明从第一次改动到最后一次读回一直占着
flush 0 || { echo "核对完成之前 writer 就退出了，期间别人可能动过这些分区，请重新运行"; exit 1; }
exec {to}>&-
wait "$writer" 2> /dev/null || true
remind
