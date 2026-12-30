#!/system/bin/sh
# 查看或改变双系统菜单的默认项。在平板上用 root 运行：TWRP 的 adb shell，或已 root 的安卓。
#
#   record.sh show      显示现在的记录，不写
#   record.sh android   以后默认安卓
#   record.sh ipados    以后默认 iPadOS
#
# 记录在 ipados-hashes 分区的最后一块（4096 字节）。校验数据只用到分区的前 18033 块，后面 399 块是空的。
# 那一块既不是空的也不是我们的记录时拒绝写入。镜像要用 build.py --remember 1 或 2 生成才会读它。
# 格式见 stage/Record.h。测试时可以用环境变量 DEVICE（文件）和 START（分区开头的块号）代替真实分区。
set -eu

BLOCK=4096
if [ -z "${DEVICE:-}" ]; then
  LINK=/dev/block/by-name/ipados-hashes
  [ -e "$LINK" ] || LINK=/dev/block/bootdevice/by-name/ipados-hashes
  DEVICE=$(readlink -f "$LINK")
  NAME=${DEVICE##*/}
  case $NAME in sda[0-9]*) ;; *) echo "ipados-hashes 不在第一个逻辑单元上：$NAME"; exit 1 ;; esac
  START=$(($(cat "/sys/class/block/$NAME/start") / 8))      # 内核以 512 字节为单位
  COUNT=$(($(cat "/sys/class/block/$NAME/size") / 8))
else
  COUNT=$(($(wc -c < "$DEVICE") / BLOCK))
fi
LAST=$((COUNT - 1)) LBA=$((START + COUNT - 1))
[ "$COUNT" -gt 18033 ] || { echo "分区只有 $COUNT 块，没有空余"; exit 1; }

read_block() { dd if="$DEVICE" bs=$BLOCK skip=$LAST count=1 2>/dev/null | od -An -v -tx1 | tr -d ' \n'; }
word() { printf '%02x%02x%02x%02x' $(($1 & 255)) $(($1 >> 8 & 255)) $(($1 >> 16 & 255)) $(($1 >> 24 & 255)); }
# "GTS7DUAL"、版本 1、块号、选择、选择取反，后面补 0
record() {
  text=475453374455414c$(word 1)$(word $LBA)$(word "$1")$(word $((4294967295 - $1)))
  while [ ${#text} -lt $((BLOCK * 2)) ]; do text=${text}00000000000000000000000000000000; done
  echo "$text" | cut -c1-$((BLOCK * 2))
}
binary() { # 十六进制变成字节
  rest=$1 line=
  while [ -n "$rest" ]; do
    line=$line\\$(printf '%03o' "0x${rest%"${rest#??}"}")
    rest=${rest#??}
  done
  printf "$line"
}

now=$(read_block)
case $now in
  "$(record 1)") state=android ;;
  "$(record 2)") state=ipados ;;
  *[!0]*) state=unknown ;;
  *) state=empty ;;
esac
echo "$DEVICE 的第 $LAST 块（磁盘上第 $LBA 块）：$state"

case ${1:-show} in
  show) ;;
  android | ipados)
    [ "$state" != unknown ] || { echo "那一块有别的内容，不写"; exit 1; }
    [ "$state" != "$1" ] || { echo "已经是 $1"; exit 0; }
    [ "$1" = android ] && new=1 || new=2
    want=$(record $new)
    # 只有前 32 字节不是 0，其余由 dd 补齐
    binary "$(echo "$want" | cut -c1-64)" | dd of="$DEVICE" bs=$BLOCK seek=$LAST count=1 conv=sync,notrunc 2>/dev/null
    sync
    [ "$(read_block)" = "$want" ] || { echo "写入后读回不一致"; exit 1; }
    echo "默认改为 $1" ;;
  *) sed -n '2,12s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
