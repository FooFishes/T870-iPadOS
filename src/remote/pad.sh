#!/usr/bin/env bash
# 对平板运行 adb，自动判断平板接在本机还是远程电脑上。
#   pad.sh where            平板在哪里、处于什么状态
#   pad.sh <adb 参数…>      例如 pad.sh shell id
# 接在远程电脑上时，用一条临时 SSH 隧道连接它的 adb；端口只监听两边的 127.0.0.1，命令结束即关闭。
# 环境变量：PAD=local|remote 指定位置，PAD_SSH 为 SSH 主机名（默认 t870-win，也可以是 t870-mac）
set -euo pipefail

PAD_SSH=${PAD_SSH:-t870-win}
PAD=${PAD:-auto}
# 远程命令：启动 adb，报告就绪，然后等到管道关闭
if [ "$PAD_SSH" = t870-win ]; then
  # 这台电脑的环境变量指定 5038，但常驻的 adb 服务在 5037。Windows 上只有一个服务能占用平板，所以明确用 5037
  adb_port=5037
  remote="adb -P $adb_port start-server >nul 2>&1 & echo ready& findstr x >nul"
else
  adb_port=5037
  remote="/opt/homebrew/bin/adb start-server >/dev/null 2>&1; echo ready; exec cat >/dev/null"
fi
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
coproc TUNNEL { exec ssh -o BatchMode=yes -o LogLevel=ERROR -o ConnectTimeout=8 -o ExitOnForwardFailure=yes \
  -L "127.0.0.1:$port:127.0.0.1:$adb_port" "$PAD_SSH" "$remote"; }
tunnel=$TUNNEL_PID
trap 'kill $tunnel 2>/dev/null || true' EXIT
read -r line <&"${TUNNEL[0]}" && [[ $line = ready* ]] || { echo "连不上 $PAD_SSH" >&2; exit 1; }

if [ "$1" = where ]; then
  s=$(state adb -P "$port"); echo "$PAD_SSH：${s:-未连接}"
else
  adb -P "$port" "$@"
fi
