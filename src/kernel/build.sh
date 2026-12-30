#!/usr/bin/env bash
# 在 WSL 里用上游 UniXNU 和本仓库的 src/device 编译内核。只做编译，不接触平板。
#   build.sh setup   取上游源码，放好输入
#   build.sh build   编译内核
# 环境变量：WORK 工作目录，IPADOS 本仓库路径，JOBS 并行数
#   WIRELESS=none                         不放无线驱动和固件，供测试其余部分；不写时缺少它们就停下
#   GTS7L_DSP_FIRMWARE=slpi,adsp,files    放进协处理器的固件，日用镜像需要，见 src/device/scripts/build-gts7l-dsp.py
set -euo pipefail

WORK=${WORK:-$HOME/unixnu}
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
  # 记下用什么源码编译，打包时核对。编译到一半改了源码、编译失败，都不会留下对得上的记录
  local tool=$IPADOS/src/uefi/manifest.py source
  source=$(python3 -B "$tool" sources "${UNIXNU_DEVICE:-$IPADOS/src/device}")
  rm -f "$OUT/kernel/build.txt"
  cd "$CORE"
  # 对 UniXNU 编译脚本的修改，已经打过的跳过
  for p in "$IPADOS"/src/kernel/patches/*.patch; do
    git apply --reverse --check "$p" 2>/dev/null || git apply "$p"
  done
  # Safari 等应用的后台组件，每次都从 IPSW 重新取，放在这次编译自己的目录里。没有 IPSW 时照常编译，内核里记着没有
  local ipsw=$IPADOS/third-party/ipsw/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw
  unset GTS7L_APP_CRYPTEX
  if [ -f "$ipsw" ]; then
    CRYPTEX=$(mktemp -d); trap 'rm -rf "$CRYPTEX"' EXIT
    python3 -B "$IPADOS/src/kernel/app-cryptex.py" "$ipsw" "$CRYPTEX"
    export GTS7L_APP_CRYPTEX=$CRYPTEX
  else
    echo "没有 $ipsw，App Cryptex 不启用"
  fi
  ./unixnu defconfig gts7lwifi_defconfig
  # UniXNU 用未登录的 GitHub API 取这几个列表，容易超出次数限制；事先用 gh 取好
  mkdir -p "$OUT/tree/.cache/sources"
  cp --update=none "$IPADOS"/third-party/xnu-listings/xnu-*.json "$OUT/tree/.cache/sources/"
  ./unixnu build kernel -j "$JOBS"
  python3 -B "$tool" record "$OUT/kernel/kernel.macho" "$source"
  sha256sum "$OUT/kernel/kernel.macho"
}

case ${1:-} in
  setup | build) "$1" ;;
  *) sed -n '2,7s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
