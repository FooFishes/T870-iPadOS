#!/bin/sh
# 在平板的 TWRP 里执行 plan.py 的方案；在电脑的模拟磁盘上演练时用的也是这一份。
#   on-pad.sh <目录> <磁盘> <userdata 分区> <挂载点> check|shrink|table
# check   只读：确认磁盘、分区表、文件系统与方案制定时一致
# shrink  缩小已挂载的文件系统并确认结果，然后卸载。分区表不变，这时中止也没有问题
# table   先写备份分区表，读回一致后再写主分区表
# 平板的 shell 只有 32 位整数，所以这里只计算块数，字节数由 plan.py 算好
# 平板的 4.19 内核缩小 f2fs 后，检查点的 SIT 日志里可能留下指向已删除区段的空记录，重启后挂载失败
# （dmesg：Wrong journal entry on segno …），fsck.f2fs 只提示 build_sit_entries: segno(…) is invalid。
# 改分区表之前要先看 fsck 输出里有没有这一行；处理经过见 PROGRESS.md
# 任何一步不符合预期就停下，不自动重试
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
# F2FS 两份超级块里的块数（偏移 1024 + 36，小端 64 位，这里高 32 位必须为 0）
blocks() {
  fresh
  for at in 1024 5120; do
    dd if="$user" bs=4 skip=$((at / 4 + 9)) count=2 2> /dev/null | od -An -tu4 | tr -s ' '
  done | sort -u | tr '\n' ' '
}
mounted() { grep -c " $data f2fs rw," /proc/mounts || true; }

[ "$(blockdev --getsize64 "$disk")" = "$DISK_BYTES" ] || stop "磁盘大小不对"
[ "$(blockdev --getsize64 "$user")" = "$USER_BYTES" ] || stop "userdata 大小不对"
case $step in
  check)
    table before || stop "分区表与制定方案时不同"
    [ "$(blocks)" = " $FILESYSTEM 0 " ] || stop "文件系统大小与制定方案时不同：$(blocks)"
    [ "$(mounted)" = 1 ] || stop "$data 没有以可写的 F2FS 挂载"
    [ "$(stat -f -c '%S' "$data")" = 4096 ] || stop "文件系统的块大小不对"
    [ "$(stat -f -c '%a' "$data")" -gt $((FILESYSTEM - REQUEST + 2097152)) ] || stop "可用空间不够"
    echo "检查通过，没有写入" ;;
  shrink)
    table before || stop "分区表与制定方案时不同"
    [ "$(mounted)" = 1 ] || stop "$data 没有以可写的 F2FS 挂载"
    ./shrink "$data" "$REQUEST" || stop "内核拒绝缩小（errno $?），分区表没有改动"
    [ "$(blocks)" = " $EXPECTED 0 " ] || stop "缩小后的大小不对：$(blocks)，分区表没有改动"
    # 先卸载绑定在上面的目录，例如 /sdcard
    for m in $(grep "^$(grep " $data f2fs " /proc/mounts | cut -d' ' -f1) " /proc/mounts | cut -d' ' -f2 | sort -r); do
      umount "$m" || stop "不能卸载 $m，分区表没有改动"
    done
    [ "$(blocks)" = " $EXPECTED 0 " ] || stop "卸载后的大小不对"
    echo "文件系统已缩小到 $EXPECTED 块并卸载" ;;
  table)
    table before || stop "分区表与制定方案时不同"
    [ "$(blocks)" = " $EXPECTED 0 " ] && [ "$EXPECTED" -le "$LIMIT" ] || stop "文件系统还没有缩小"
    grep -q "^$user " /proc/mounts && stop "userdata 还挂载着"
    dd if=backup.after of="$disk" bs=4096 seek="$BACKUP_AT" conv=notrunc,fsync 2> /dev/null
    fresh
    dd if="$disk" bs=4096 skip="$BACKUP_AT" count=5 2> /dev/null | cmp - backup.after || stop "备份分区表读回不一致，主分区表没有改动"
    dd if=primary.after of="$disk" bs=4096 conv=notrunc,fsync 2> /dev/null
    table after || stop "主分区表读回不一致，不要重启"
    echo "两份分区表都已写入并读回一致，重启后生效" ;;
  *) stop "没有这个步骤：$step" ;;
esac
