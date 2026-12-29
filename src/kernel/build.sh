#!/usr/bin/env bash
# 在 WSL 里用上游 UniXNU 和本仓库的 src/device 编译内核。只做编译，不接触平板。
#   build.sh setup   取上游源码，放好输入
#   build.sh build   编译内核
# 环境变量：WORK 工作目录，IPADOS 本仓库路径，JOBS 并行数
set -euo pipefail

WORK=${WORK:-$HOME/unixnu-t870}
IPADOS=${IPADOS:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}
JOBS=${JOBS:-24}
UNIXNU_REV=8d507acef18c003e276199af3a72edecf27fa881

CORE=$WORK/UniXNU
OUT=$CORE/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi
export NO_COLOR=1

setup() {
  mkdir -p "$WORK"
  if [ ! -d "$CORE" ]; then
    git clone -q --filter=blob:none https://github.com/UniXNU/UniXNU "$CORE"
    git -C "$CORE" checkout -q "$UNIXNU_REV"
  fi
  cat > "$CORE/unixnu.local.toml" <<T
[build]
device = "$IPADOS/src/device"
ipsw = "$IPADOS/third-party/ipsw/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw"
jobs = $JOBS
T
  cd "$CORE"
  ./unixnu defconfig gts7lwifi_defconfig
  ./unixnu fetch
  ./unixnu ipsw fetch
}

build() {
  cd "$CORE"
  # 对 UniXNU 编译脚本的修改，已经打过的跳过
  for p in "$IPADOS"/src/kernel/patches/*.patch; do
    git apply --reverse --check "$p" 2>/dev/null || git apply "$p"
  done
  ./unixnu defconfig gts7lwifi_defconfig
  # UniXNU 用未登录的 GitHub API 取这几个列表，容易超出次数限制；事先用 gh 取好
  mkdir -p "$OUT/tree/.cache/sources"
  cp --update=none "$IPADOS"/third-party/xnu-listings/xnu-*.json "$OUT/tree/.cache/sources/"
  ./unixnu build kernel -j "$JOBS"
  sha256sum "$OUT/kernel/kernel.macho"
}

case ${1:-} in
  setup | build) "$1" ;;
  *) sed -n '2,5s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
