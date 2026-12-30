#!/usr/bin/env bash
# 在平板上测试一个 boot 镜像。只写 boot 分区，测试后恢复成备份，平板停在 TWRP。
#   test-boot.sh run <镜像> <日志目录>   写入、重启、等平板自己回到 TWRP，再执行 collect
#   test-boot.sh collect <日志目录>      取回日志并恢复 boot；平板没有自己回来时，用按键进 TWRP 后执行
# 环境变量：PAD_SSH 见 pad.sh，WAIT 为等待平板回来的秒数
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
export MSYS_NO_PATHCONV=1

BACKUP=t870/backup/partitions/boot.img
BACKUP_SHA=567452725cd9514e610dfab85d64bd7a7f1a2d965a6f0c8dab24102975faeab4
pad() { bash src/remote/pad.sh "$@" < /dev/null; }
state() { pad where 2>/dev/null | sed 's/.*：//' || true; }
# 每次开机都不同，用来确认平板真的重启过
boot_id() { pad shell 'cat /proc/sys/kernel/random/boot_id' 2>/dev/null | tr -d '\r' | tail -1 || true; }
push() { pad push "$(cygpath -m "$1")" "$2" | tail -1; }

# 电源芯片记下的上一次断电和这一次开机的原因。TWRP 的内核日志很快会被覆盖，所以一回来就取。
# 只取这几种行：内核日志里别的行可能带有序列号
power_reason() {
  local try
  mkdir -p "$1"
  # TWRP 刚启动时 adb 会断开一次，取不到就重试
  for try in 1 2 3 4 5 6; do
    pad shell 'echo "reset_reason $(cat /proc/reset_reason)"; dmesg' 2>/dev/null | tr -d '\r' |
      grep -ai '^reset_reason\|PMIC@SID\|power-on reason\|power-off reason\|update_reset_reason' |
      grep -aiv 'serial\|androidboot\|command line' > "$1/power-reason.txt" || true
    [ -s "$1/power-reason.txt" ] && break
    sleep 1
  done
  if [ -s "$1/power-reason.txt" ]; then cut -c1-200 "$1/power-reason.txt" | head -12; else echo "没有取到断电原因"; fi
}

wait_recovery() {
  local end=$((SECONDS + $1))
  while [ $SECONDS -lt $end ]; do
    if [ "$(state)" = recovery ]; then return 0; fi
    sleep 3
  done
  return 1
}

# 重启到系统，并确认平板真的离开了 TWRP。TWRP 刚启动时这条命令可能不起作用，所以要重试
leave_recovery() {
  local try i now
  for try in 1 2 3 4; do
    pad shell 'twrp reboot system' > /dev/null 2>&1 || true
    for i in 1 2 3 4 5; do
      sleep 2
      now=$(boot_id)
      [ "$now" = "$1" ] || { sleep 2; [ "$(boot_id)" = "$1" ] || return 0; }
    done
    echo "$(date +%T) 平板还在 TWRP，再次重启（第 $((try + 1)) 次）"
  done
  return 1
}

# 在平板上执行：$1 镜像 $2 字节数 $3 镜像的 SHA-256。by-name 是符号链接，确认它指向的分区再写
write_boot() {
  local out
  out=$(bash src/remote/pad.sh shell <<W
P=/dev/block/sda22
h() { sha256sum | cut -d' ' -f1; }
[ "\$(readlink -f /dev/block/by-name/boot)" = \$P ] && [ "\$(h < $1)" = $3 ] || { echo "检查不通过，没有写入"; exit 1; }
dd if=$1 of=\$P bs=1048576 conv=fsync 2>/dev/null
sync; echo 3 > /proc/sys/vm/drop_caches
[ "\$(head -c $2 \$P | h)" = $3 ] && echo "写入并读回校验一致" || echo "读回不一致"
W
  ) || true
  echo "$out"
  [[ $out = *校验一致 ]]
}

# TWRP 刚启动时 adb 会断开一次，所以失败后重试
restore() {
  local try
  for try in 1 2 3; do
    push $BACKUP /tmp/boot-backup.img || true
    if write_boot /tmp/boot-backup.img "$(stat -c %s $BACKUP)" $BACKUP_SHA; then
      echo "boot 已恢复成备份"
      return 0
    fi
    sleep 5
    wait_recovery 30 || true
  done
  echo "boot 没有恢复"
  return 1
}

collect() {
  mkdir -p "$1"
  # 内核停止或提前重启时，原因只在这份日志里。adb 断开时重试，确实没有时才说没有
  local try
  for try in 1 2 3 4 5 6; do
    pad pull /sys/fs/pstore/console-ramoops-0 "$(cygpath -m "$1/console-ramoops-0")" 2> /dev/null | tail -1 && break
    [ "$(pad shell 'ls /sys/fs/pstore | wc -l' 2>/dev/null | tr -d '\r')" = 0 ] && { echo "平板上没有上一次的内核日志"; break; }
    sleep 2
  done
  # 三星引导程序对上一次异常复位的摘要。RWC 是它的计数，没有增加说明内容是以前的
  pad shell cat /proc/auto_comment 2>/dev/null | tr -d '\r' > "$1/reset-summary.txt" || true
  echo "异常复位计数 $(grep -o 'RWC=[0-9]*' "$1/reset-summary.txt" | head -1)，原因 $(grep -o 'Upload Cause.*' "$1/reset-summary.txt" | head -1)"
  restore
}

run() {
  local size sha before after
  size=$(stat -c %s "$1") sha=$(sha256sum "$1" | cut -d' ' -f1)
  [ "$(sha256sum $BACKUP | cut -d' ' -f1)" = $BACKUP_SHA ] || { echo "本机的 boot 备份不对"; exit 1; }
  # TWRP 刚启动时 adb 会断开一次，先等一会儿再判断，免得把它又重启一遍
  if ! wait_recovery 20; then
    pad reboot recovery
    sleep 15
    wait_recovery 90 || { echo "没有进入 TWRP"; exit 1; }
  fi
  # 备份先放进平板内存，写入出错可以立刻写回
  push $BACKUP /tmp/boot-backup.img
  push "$1" /tmp/boot-test.img
  if ! write_boot /tmp/boot-test.img "$size" "$sha"; then
    restore
    exit 1
  fi
  before=$(boot_id)
  [ ${#before} = 36 ] || { echo "读不到平板的开机编号"; restore; exit 1; }
  leave_recovery "$before" || { echo "平板没有重启"; restore; exit 1; }
  echo "$(date +%T) 已重启，等平板自己回到 TWRP"
  local start=$SECONDS
  sleep 20
  after=
  while wait_recovery $((${WAIT:-240} - SECONDS + start)); do
    after=$(boot_id)
    [ ${#after} = 36 ] && [ "$after" != "$before" ] && break
    sleep 3
  done
  [ ${#after} = 36 ] && [ "$after" != "$before" ] || { echo "$((SECONDS - start)) 秒内没有回到 TWRP，请用按键进入后执行 collect"; exit 2; }
  echo "$(date +%T) 已回到 TWRP，共 $((SECONDS - start)) 秒"
  power_reason "$2"
  collect "$2"
}

case ${1:-} in
  run) [ $# = 3 ] && run "$2" "$3" ;;
  collect) [ $# = 2 ] && collect "$2" ;;
  *) sed -n '2,5s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
