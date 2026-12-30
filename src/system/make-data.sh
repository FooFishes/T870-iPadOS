#!/usr/bin/env bash
# 制作 iPadOS 数据卷的起始镜像。在 Windows 的 Git Bash 里运行。
#   make-data.sh [大小]      例如 100g，默认 100g；镜像是稀疏文件，实际只占几 MB
# 格式化 APFS 需要 macOS，由 MacBook 完成：只用一个临时目录，结束或中断时卸载并删除，结果直接经 SSH 传回。
# 环境变量：PAD_SSH 为 MacBook 的 SSH 主机名，WORK 为 WSL 里的工作目录（默认 ~/unixnu），DATA 是其中存放数据卷的目录，
#           PLUGIN 为 src/metal/build-plugin.sh 编译的 Metal 插件，会放进数据卷；确实不要时写 PLUGIN=none
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
export MSYS_NO_PATHCONV=1

SIZE=${1:-100g}
MAC=${PAD_SSH:-t870-mac}
WORK=${WORK:-\$HOME/unixnu}
DATA=${DATA:-$WORK/data}
SYSTEM=${SYSTEM:-$WORK/boot/system.img}
PLUGIN=${PLUGIN:-$WORK/metal/out/NativeAdrenoMetal.bundle}
[[ $SIZE =~ ^[0-9]+g$ ]] || { echo "大小的写法是 100g"; exit 2; }
linux() { wsl -d Ubuntu-26.04 -- bash -c "$1"; }

# 在 MacBook 上执行：标准输入是 tar，标准输出是镜像（tar 格式，跳过空洞）
read -r -d '' ON_MAC <<'M' || true
set -euo pipefail
work=$(mktemp -d "${TMPDIR:-/tmp}/t870-data.XXXXXX") device=
clean() {
  cd /
  if [ -n "$device" ]; then hdiutil detach "$device" -force > /dev/null 2>&1 || true; fi
  rm -rf "$work"
}
trap clean EXIT
trap "exit 1" HUP INT TERM PIPE
attach() {
  hdiutil attach -imagekey diskimage-class=CRawDiskImage -nobrowse "$@" "$work/data.img" > "$work/attached"
  device=$(awk "NR == 1 { print \$1 }" "$work/attached")
}
cat > "$work/var.tar"
mkfile -n SIZE "$work/data.img"
attach -nomount
newfs_apfs -e -v Data "$device" >&2
hdiutil detach "$device" > /dev/null; device=
mkdir "$work/volume"
attach -owners off -mountpoint "$work/volume"
COPYFILE_DISABLE=1 tar -xpf "$work/var.tar" -C "$work/volume"
rm -rf "$work/volume/.fseventsd" "$work/volume/.Trashes" "$work/volume/.Spotlight-V100"
sync
hdiutil detach "$device" > /dev/null; device=
COPYFILE_DISABLE=1 tar -C "$work" -cf - data.img
M
ON_MAC=${ON_MAC//SIZE/$SIZE}
images() { ssh -o BatchMode=yes "$MAC" 'hdiutil info | grep -c "^image-path"; ls "$TMPDIR" | grep -c "^t870-data" || true' 2> /dev/null | tr '\n' ' '; }

before=$(images)
linux "mkdir -p $DATA && python3 src/system/make-data.py pack $SYSTEM $DATA/data.tar $PLUGIN"
linux "cat $DATA/data.tar" | ssh -o BatchMode=yes "$MAC" "bash -c '$ON_MAC'" | linux "cat > $DATA/data.new.tar"
after=$(images)
# 前一个数是挂载的映像个数，后一个是临时目录个数
[ "$before" = "$after" ] && [[ $after = *" 0 " ]] || { echo "MacBook 上可能有残留：之前 $before，之后 $after"; exit 1; }
echo "MacBook 上没有残留"
linux "set -e; cd $DATA; rm -rf new; mkdir new; tar -xSf data.new.tar -C new; mv new/data.img data.new; rm -r new data.new.tar
cd - > /dev/null; python3 src/system/make-data.py finish $DATA/data.tar $DATA/data.new; mv $DATA/data.new $DATA/data.img
ls -ls $DATA/data.img | cut -d' ' -f1,6-; sha256sum $DATA/data.img | cut -c1-16"
