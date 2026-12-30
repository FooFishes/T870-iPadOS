#!/usr/bin/env bash
# 编译“安装”应用（src/apps/Installer）。iPhoneOS SDK 只能在 MacBook 上用，所以和 Metal 插件一样
# 送到 MacBook 的临时目录里编译，结束或中断时删除，前后核对没有残留。在 Windows 的 Git Bash 里运行：
#   build-installer.sh            编译，结果（Installer.app，临时签名）存到 WSL 的 ~/unixnu/apps/out
#   build-installer.sh check      查看 MacBook 上有没有本脚本的临时目录
# 环境变量：PAD_SSH 为 MacBook 的 SSH 主机名；WORK 为 WSL 里的工作目录（默认 ~/unixnu），OUT 是其中的结果目录。
# 说明：这是用户空间程序，由协调者在 MacBook 上构建；此处（WSL/cctools）没有 iPhoneOS SDK，不能编译。
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
export MSYS_NO_PATHCONV=1
MAC=${PAD_SSH:-t870-mac}
WORK=${WORK:-\$HOME/unixnu}
OUT=${OUT:-$WORK/apps/out}
linux() { wsl -d Ubuntu-26.04 -- bash -c "$1"; }
mac() { ssh -o BatchMode=yes "$MAC" "$1"; }

# 在 MacBook 上执行：标准输入是源码（tar），标准输出是结果（tar）。env -i 去掉原环境，全部指向临时目录。
read -r -d '' ON_MAC <<'M' || true
set -euo pipefail
work=$(mktemp -d "${TMPDIR:-/tmp}/t870-installer.XXXXXX")
clean() { cd /; chmod -R u+w "${work:?}" 2>/dev/null || true; rm -rf "${work:?}"; }
trap clean EXIT; trap "exit 1" HUP INT TERM PIPE
work=$(cd "$work" && pwd -P)
mkdir "$work/src" "$work/home" "$work/tmp"
tar -xzf - -C "$work/src"
cd "$work/src"
env -i HOME="$work/home" TMPDIR="$work/tmp" PATH=/usr/bin:/bin:/usr/sbin:/sbin LANG=en_US.UTF-8 \
  DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer /bin/bash -eu -c '
  app=Installer.app; rm -rf "$app"; mkdir "$app"
  cp Installer/Info.plist "$app/Info.plist"
  xcrun --sdk iphoneos clang -arch arm64 -mios-version-min=17.0 -fobjc-arc -O2 -Wall \
    -framework UIKit -framework Foundation \
    Installer/InstallerApp.m Installer/import_file.c Installer/macho_scan.c -o "$app/Installer"
  # 临时（ad-hoc）签名，带受限授权；CDHash 由链接器/签名写入，装入启动信任表（见 ipa.py module）
  codesign -f -s - --entitlements Installer/Installer.entitlements "$app/Installer"
  plutil -lint "$app/Info.plist" >&2
  tar -cf - "$app"
' 1>&3
M

names() { mac 'for d in "$TMPDIR" /tmp "$HOME"; do ls -A "$d" 2>/dev/null | sed "s|^|${d%/}/|"; done' | sort -u; }

case ${1:-build} in
  check) names | grep -i 't870-installer' || echo "没有残留"; ;;
  build)
    before=$(names); status=0
    linux "mkdir -p $OUT"
    tar -czf - -C src/apps Installer | mac "exec 3>&1; bash -c '$ON_MAC'" | linux "tar -xf - -C $OUT" || status=$?
    after=$(names)
    new=$(comm -13 <(echo "$before") <(echo "$after")); [ -z "$new" ] || echo "MacBook 上可能有残留：$new"
    [ $status = 0 ] && linux "ls -la $OUT/Installer.app" || { echo "编译失败"; exit 1; }
    ;;
  *) sed -n '2,9p' "$0"; exit 2 ;;
esac
