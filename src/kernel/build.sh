#!/usr/bin/env bash
# 在 WSL 里从零构建 T870 的 iPadOS 17.7.11 内核。只做编译，不接触平板。
#   build.sh setup   取源码、套补丁、放好输入
#   build.sh first   第一份内核（没有屏幕、显卡、USB、Wi-Fi，供第二步作参考）
#   build.sh full    完整内核
# 环境变量：WORK 工作目录，IPADOS 本仓库路径，JOBS 并行数
set -euo pipefail

WORK=${WORK:-$HOME/unixnu}
IPADOS=${IPADOS:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}
JOBS=${JOBS:-24}

DEVICE_REPO=https://github.com/randwardatake/unixnu-gts7lwifi
DEVICE_REV=d7859eb3cf5030291e1bfcde6f9e34cae4f05825
# 参考移植的三个主机补丁能完整套用的 UniXNU 版本
UNIXNU_REV=4144043a
WIFI_REV=28de7b9
MU_REV=e97f9b034687e383eb9404bf27517bfb4445e5ec

DEVICE=$WORK/UniXNU-gts7lwifi
CORE=$WORK/UniXNU-base
MU=$WORK/Mu-Silicium
WIFI=$WORK/Ath12kWifi
OUT=$CORE/out/gts7lwifi/ipados-17.7.11-21H461
IPSW=$IPADOS/third-party/ipsw/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw
export UNIXNU_UEFI=$MU T970_ATH12K_WIFI_DIR=$WIFI NO_COLOR=1
# 新版 git 默认的 cone 模式不接受 Wi-Fi 抓取脚本里带前导斜杠的路径；编译 Wi-Fi 时还会再调用一次，所以全程保留
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=core.sparseCheckoutCone GIT_CONFIG_VALUE_0=false

commit() { git -c user.name=local -c user.email=local@localhost commit -q "$@"; }

# prepare-xnu-source.py 用未登录的 GitHub API 列目录，次数很容易用完；列表改由 Windows 侧的 gh 取好放在这里
copy_listings() {
  mkdir -p "$1/.cache/sources"
  cp -n "$IPADOS"/third-party/xnu-listings/xnu-*.json "$1/.cache/sources/" 2>/dev/null || true
}

setup() {
  mkdir -p "$WORK"
  if [ ! -d "$DEVICE" ]; then
    git init -q "$DEVICE"
    git -C "$DEVICE" fetch -q --depth 1 "$DEVICE_REPO" "$DEVICE_REV"
    git -C "$DEVICE" checkout -q -b ref FETCH_HEAD
  fi
  if [ ! -d "$CORE" ]; then
    git clone -q --filter=blob:none https://github.com/UniXNU/UniXNU "$CORE"
    git -C "$CORE" checkout -q "$UNIXNU_REV"
    git -C "$CORE" apply "$DEVICE"/docs/host-patches/unixnu-main/*.patch
  fi
  if [ ! -d "$MU" ]; then
    git init -q "$MU"
    git -C "$MU" fetch -q --depth 1 https://github.com/Project-Silicium/Mu-Silicium "$MU_REV"
    git -C "$MU" checkout -q FETCH_HEAD
  fi
  if [ ! -d "$WIFI" ]; then
    git clone -q --filter=blob:none https://github.com/UniXNU/Ath12kWifi "$WIFI"
    git -C "$WIFI" checkout -q "$WIFI_REV"
  fi
  wifi_sources

  # 本机固件，目录在设备仓库里是被忽略的
  mkdir -p "$DEVICE/.cache/firmware"
  cp -r --update=none "$IPADOS"/t870/firmware/. "$DEVICE/.cache/firmware/"
  cat > "$CORE/unixnu.local.toml" <<T
[build]
device = "../UniXNU-gts7lwifi"
uefi = "../Mu-Silicium"
ipsw = "$IPSW"
jobs = $JOBS
T
  compile_branch
  # fetch 会取子模块（签名工具在其中）和 XNU 源码
  (cd "$CORE" && ./unixnu defconfig gts7lwifi_defconfig && ./unixnu fetch && ./unixnu ipsw fetch)
  placeholder_policies
}

wifi_sources() {
  cd "$WIFI"
  if ! bash tools/fetch-sources.sh; then
    # FreeBSD 分支有了新提交，切到 source-lock.json 锁定的提交后重来
    local commit
    commit=$(python3 -c 'import json; print(json.load(open("tools/source-lock.json"))["freebsd"]["commit"])')
    git -C deps/freebsd fetch -q --depth 1 --filter=blob:none origin "$commit"
    git -C deps/freebsd checkout -q "$commit"
    bash tools/fetch-sources.sh
  fi
}

# 根分区签名策略应当由最终的系统镜像生成。这里用 64 KiB 空镜像占位，只为通过链接，不能用于启动
placeholder_policies() {
  local out=$DEVICE/.cache/firmware/root-policies key=$WORK/placeholder-key
  [ -f "$out/systemos/manifest.bin" ] && return
  mkdir -p -m 700 "$key"; mkdir -p "$out"
  openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:3072 -out "$key/owner.pem" 2>/dev/null
  openssl pkey -in "$key/owner.pem" -pubout -out "$key/owner-public.pem"
  for name in os systemos; do
    head -c 65536 /dev/zero > "$key/$name.img"
    python3 "$CORE/kits/VerifiedRoot/tools/manifest.py" --image "$key/$name.img" \
      --private-key "$key/owner.pem" --public-key "$key/owner-public.pem" \
      --volume-uuid "$(cat /proc/sys/kernel/random/uuid)" --generation 1 --output "$out/$name" > /dev/null
  done
  echo '占位策略：仅供编译验证，不能用于启动' > "$out/PLACEHOLDER.txt"
}

# t870-compile：只编第一份内核必需的附属库；t870-full：参考配置原样，加上由本机固件生成的显卡固件源码
compile_branch() {
  cd "$DEVICE"
  if ! git rev-parse -q --verify t870-compile > /dev/null; then
    git switch -q -c t870-compile ref
    for recipe in gop-legacy-display adreno650 qcom-usb-debug qcom-dwc3 sheng-sd t970-wifi boot-progress; do
      sed -i "s/^\( *\)\"build-$recipe\.py/\1# \"build-$recipe.py/" board.toml
    done
    sed 's/^CONFIG_XNU_BUILD_ARCHIVES=n/CONFIG_XNU_BUILD_ARCHIVES=y/' \
      configs/gts7lwifi_bootstrap_defconfig > configs/t870_compile_defconfig
    git add -A; commit -m 't870: first kernel configuration'
  fi
  git checkout -q -- .
  if ! git rev-parse -q --verify t870-full > /dev/null; then
    git switch -q -c t870-full ref
    # 参考脚本只在 macOS 上用过，用 brew 找 LLVM；换成系统里的 LLVM
    sed -i "s#^llvm = Path(subprocess.run(\['brew', '--prefix', 'llvm'\].*#llvm = Path(shutil.which('llvm-nm')).resolve().parent#" \
      scripts/build-t970-wifi.py
    commit -a -m 't870: find llvm tools without Homebrew'
    # UniXNU 不认识 ShengSd，不会把它放进源码树，脚本便悄悄生成空库；改为直接从设备仓库取源码
    sed -i -e "s#^    source = ROOT / 'drivers/ShengSd/ShengSd.cpp'#    source = Path(os.environ['UNIXNU_DEVICE']) / 'drivers/ShengSd/ShengSd.cpp'#" \
      -e "s#str(source.relative_to(ROOT))#str(source)#" -e 's#^import json$#import json\nimport os#' scripts/build-sheng-sd.py
    commit -a -m 't870: build ShengSd from the device repository'
  fi
  git switch -q t870-full
  python3 scripts/gen-gpu-firmware-a650.py
}

use_branch() { git -C "$DEVICE" checkout -q -- .; git -C "$DEVICE" switch -q "$1"; }

first() {
  use_branch t870-compile
  cd "$CORE"
  ./unixnu defconfig t870_compile_defconfig
  copy_listings "$OUT/t870_compile/tree"
  # 触摸库要用已有内核作参考，第一次必然停在 ShengHidInput；此时其余库已经编好
  if ./unixnu build kernel -j "$JOBS"; then return; fi
  grep -q 'No reference candidate available' "$OUT/t870_compile/logs/component-ShengHidInput.log"
  sed -i 's/^CONFIG_XNU_BUILD_ARCHIVES=y/CONFIG_XNU_BUILD_ARCHIVES=n/' "$OUT/t870_compile/.config"
  ./unixnu build kernel -j "$JOBS"
}

full() {
  local previous=$OUT/t870_compile/kernel full=$OUT/gts7lwifi
  use_branch t870-full
  cd "$CORE"
  ./unixnu defconfig gts7lwifi_defconfig
  copy_listings "$full/tree"
  mkdir -p "$full/kernel" "$full/tree/build/xnu-prelink"
  for suffix in macho json; do
    [ -f "$full/kernel/kernel.$suffix" ] || cp "$previous/kernel.$suffix" "$full/kernel/"
    cp "$previous/kernel.$suffix" "$full/tree/build/xnu-prelink/native-owner-ufs-cpu-desktop-t870-candidate.$suffix"
  done
  ./unixnu build kernel -j "$JOBS"
  # 参考脚本编译失败时可能只留一个空库并照常返回成功
  if grep -l 'wrote an empty' "$full"/logs/archive-*.log; then
    echo '以上附属库是空的，内核缺少对应驱动' >&2
    return 1
  fi
  sha256sum "$full/kernel/kernel.macho"
}

case ${1:-} in
  setup | first | full) "$1" ;;
  *) sed -n '2,6s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
