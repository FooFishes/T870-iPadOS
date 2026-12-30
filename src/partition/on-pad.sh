#!/bin/sh
# 在平板的 TWRP 里执行 plan.py 的方案；在电脑的模拟磁盘上演练时用的也是这一份。
#   on-pad.sh <目录> <磁盘> <userdata 分区> <挂载点> check|shrink|table
# check   只读：确认磁盘、分区表、文件系统与方案制定时一致
# shrink  重做 check 的全部检查，缩小已挂载的文件系统并确认结果，然后卸载。分区表不变，这时中止也没有问题
# table   先检查缩小后的文件系统，再写备份分区表，读回一致后再写主分区表
# 平板的 shell 只有 32 位整数，所以这里只计算块数，字节数由 plan.py 算好
# 任何一步不符合预期就停下，不自动重试。诊断留在 <目录> 的 fsck.txt、mount.txt、dmesg.txt
set -eu
cd "$1"
disk=$2 user=$3 data=$4 step=$5
stop() { echo "停止：$*"; exit 1; }
sha256sum -c SHA256SUMS > /dev/null || stop "文件不完整"
. ./plan.env

fresh() { sync; echo 3 > /proc/sys/vm/drop_caches; }
table() { # $1 before 或 after
  fresh
  dd if="$disk" bs=4096 count=6 2> /dev/null | cmp - "primary.$1" && dd if="$disk" bs=4096 skip="$BACKUP_AT" count=5 2> /dev/null | cmp - "backup.$1"
}
# F2FS 的块数（超级块偏移 36，小端 64 位，这里高 32 位必须为 0）。两份超级块各在一块的 1024 字节处，
# 都读满而且内容相同才输出，否则返回 1
blocks() {
  fresh
  for n in 0 1; do
    dd if="$user" of="super.$n" bs=4096 skip="$n" count=1 2> /dev/null || return 1
    [ "$(wc -c < "super.$n")" -eq 4096 ] || return 1
    dd if="super.$n" of="super.body$n" bs=1024 skip=1 2> /dev/null || return 1
  done
  cmp -s super.body0 super.body1 || return 1
  set -- $(dd if=super.body0 bs=4 skip=9 count=2 2> /dev/null | od -An -tu4)
  [ $# = 2 ] && [ "$2" = 0 ] && echo "$1"
}
size_is() { # $1 应有的块数 $2 不符时的说明
  now=$(blocks) || stop "两份超级块没有都读出来，或者内容不同。$2"
  [ "$now" = "$1" ] || stop "文件系统是 $now 块，应当是 $1 块。$2"
}

kernel=$(readlink -f "$user")
kernel=/sys/class/block/${kernel##*/}
number=$(cat "$kernel/dev") && [ -n "$number" ] || stop "读不出 $user 的设备号"
# 内核的挂载表，每行：编号 上级 设备号 根 目录 选项 … - 类型 来源 文件系统的选项。
# 比较设备号，来源写成哪个链接都一样。读不出来时返回 1，不能当成没有挂载
mounts() { list=$(cat /proc/self/mountinfo) && [ -n "$list" ] && printf '%s\n' "$list"; }
places() { # userdata 挂载在哪些目录
  list=$(mounts) || return 1
  printf '%s\n' "$list" | while read -r _ _ dev _ at _; do [ "$dev" != "$number" ] || echo "$at"; done
}
mounted() { # userdata 以可写的 F2FS 挂载在 $data 上，而且那里没有别的东西
  list=$(mounts) || return 1
  list=$(printf '%s\n' "$list" | while read -r _ _ dev _ at options rest; do
    [ "$at" = "$data" ] || continue
    rest=${rest#*- }
    echo "$dev ${options%%,*} ${rest%% *} ${rest##* }"
  done)
  case $list in "$number rw f2fs rw" | "$number rw f2fs rw,"*) [ "$(printf '%s\n' "$list" | wc -l)" -eq 1 ] ;; *) return 1 ;; esac
}
unused() { # 没有挂载，也没有映射设备占着
  at=$(places) || stop "读不出挂载信息，分区表没有改动"
  held=$(ls "$kernel/holders") || stop "读不出谁在使用 userdata，分区表没有改动"
  [ -z "$at$held" ] || stop "userdata 还在使用：$at $held"
}
ready() { # 与制定方案时一致，可以缩小
  table before || stop "分区表与制定方案时不同"
  size_is "$FILESYSTEM" "要重新制定方案"
  mounted || stop "$user 没有以可写的 F2FS 挂载在 $data"
  [ "$(stat -f -c '%S' "$data")" = 4096 ] || stop "文件系统的块大小不对"
  [ "$(stat -f -c '%a' "$data")" -gt $((FILESYSTEM - REQUEST + 2097152)) ] || stop "可用空间不够"
}

# 平板的 4.19 内核缩小 f2fs 后，检查点的 SIT 日志里可能留下指向已删除区段的空记录，重启后挂载失败
# （dmesg：Wrong journal entry on segno …）。fsck.f2fs 对它只提示 build_sit_entries: segno(…) is invalid，仍然返回 0，
# 所以要看输出的内容，再实际挂载一次。处理经过见 PROGRESS.md；没有核实那些记录指向什么之前不要清除
sound() {
  command -v fsck.f2fs > /dev/null || stop "没有 fsck.f2fs，不能检查文件系统，分区表没有改动"
  fsck.f2fs --dry-run "$user" > fsck.txt 2>&1 || stop "fsck 报告错误，见 fsck.txt，分区表没有改动"
  grep -q '^Done' fsck.txt || stop "fsck 没有运行完，见 fsck.txt，分区表没有改动"
  if grep -vF -e '[Ok..]' -e 'No error was reported' fsck.txt | grep -iE 'error|invalid|fail|assert|wrong|corrupt|mismatch|\[fix\]'; then
    stop "fsck 有上面的提示，先弄清原因，分区表没有改动"
  fi
  if ! mount -t f2fs -o ro "$user" "$data" > mount.txt 2>&1; then
    dmesg 2> /dev/null | grep -i f2fs | tail -20 > dmesg.txt || true
    stop "缩小后的文件系统不能挂载，见 mount.txt 和 dmesg.txt，分区表没有改动"
  fi
  umount "$data" || stop "不能卸载 $data，分区表没有改动"
}

[ "$(blockdev --getsize64 "$disk")" = "$DISK_BYTES" ] || stop "磁盘大小不对"
[ "$(blockdev --getsize64 "$user")" = "$USER_BYTES" ] || stop "userdata 大小不对"
# 分区要在这个磁盘上，而且从方案里的位置开始（内核以 512 字节为单位）
parent=$(readlink -f "$kernel")
parent=${parent%/*}
[ "${parent##*/}" = "$(basename "$(readlink -f "$disk")")" ] || stop "$user 不在 $disk 上"
[ "$(cat "$kernel/start")" = $((USER_AT * 8)) ] || stop "userdata 的位置不对"
case $step in
  check)
    ready
    echo "检查通过，没有写入" ;;
  shrink)
    ready   # 上次 check 以后，大小和空间都可能变了
    ./shrink "$data" "$REQUEST" || stop "内核拒绝缩小（errno $?），分区表没有改动"
    size_is "$EXPECTED" "分区表没有改动"
    # 先卸载绑定在上面的目录，例如 /sdcard
    at=$(places) || stop "读不出挂载信息，分区表没有改动"
    for m in $(printf '%s\n' "$at" | sort -r); do
      umount "$m" || stop "不能卸载 $m，分区表没有改动"
    done
    size_is "$EXPECTED" "分区表没有改动"
    echo "文件系统已缩小到 $EXPECTED 块并卸载" ;;
  table)
    table before || stop "分区表与制定方案时不同"
    [ "$EXPECTED" -le "$LIMIT" ] || stop "方案里的大小不对"
    size_is "$EXPECTED" "分区表没有改动"
    unused
    sound
    unused
    size_is "$EXPECTED" "分区表没有改动"
    table before || stop "分区表与制定方案时不同"
    dd if=backup.after of="$disk" bs=4096 seek="$BACKUP_AT" conv=notrunc,fsync 2> /dev/null || stop "备份分区表没有写成，主分区表没有改动"
    fresh
    dd if="$disk" bs=4096 skip="$BACKUP_AT" count=5 2> /dev/null | cmp - backup.after || stop "备份分区表读回不一致，主分区表没有改动"
    dd if=primary.after of="$disk" bs=4096 conv=notrunc,fsync 2> /dev/null || stop "主分区表没有写成，不要重启"
    table after || stop "主分区表读回不一致，不要重启"
    echo "两份分区表都已写入并读回一致，重启后生效" ;;
  *) stop "没有这个步骤：$step" ;;
esac
