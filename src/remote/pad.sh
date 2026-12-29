#!/usr/bin/env bash
# 对平板运行 adb，自动判断平板接在本机还是 MacBook 上。
#   pad.sh where            平板在哪里、处于什么状态
#   pad.sh <adb 参数…>      例如 pad.sh shell id
# 接在 MacBook 上时，用一条临时 SSH 隧道连接它的 adb；端口只监听两边的 127.0.0.1，命令结束即关闭。
# 环境变量：PAD=local|remote 指定位置，PAD_SSH 为 SSH 主机名（默认 t870-mac）
set -euo pipefail

PAD_SSH=${PAD_SSH:-t870-mac}
PAD=${PAD:-auto}
REMOTE_ADB=/opt/homebrew/bin/adb
[ $# -gt 0 ] || { sed -n '2,6s/^# \{0,1\}//p' "$0"; exit 2; }

# 只输出状态，不输出序列号
state() { "$@" devices 2>/dev/null | tr -d '\r' | awk -F'\t' 'NF==2{print $2}' | paste -sd, -; }

if [ "$PAD" != remote ]; then
  s=$(state adb)
  if [ -n "$s" ] || [ "$PAD" = local ]; then
    [ "$1" = where ] && { echo "本机：${s:-未连接}"; exit 0; }
    exec adb "$@"
  fi
fi

port=$((20000 + RANDOM % 20000))
# 远端的 cat 等着这边的管道；本脚本一结束，管道关闭，隧道和 cat 随之退出
coproc TUNNEL { exec ssh -o BatchMode=yes -o ConnectTimeout=8 -o ExitOnForwardFailure=yes \
  -L "127.0.0.1:$port:127.0.0.1:5037" "$PAD_SSH" \
  "$REMOTE_ADB start-server >/dev/null 2>&1; echo ready; exec cat >/dev/null"; }
tunnel=$TUNNEL_PID
trap 'kill $tunnel 2>/dev/null || true' EXIT
read -r line <&"${TUNNEL[0]}" && [ "$line" = ready ] || { echo "连不上 $PAD_SSH" >&2; exit 1; }

if [ "$1" = where ]; then
  s=$(state adb -P "$port"); echo "$PAD_SSH：${s:-未连接}"
else
  adb -P "$port" "$@"
fi
