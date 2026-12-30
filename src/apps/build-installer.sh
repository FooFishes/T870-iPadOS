#!/usr/bin/env bash
# 编译“安装”应用（src/apps/Installer）。iPhoneOS SDK 只能在 MacBook 上用，所以和 Metal 插件一样
# 送到 MacBook 的临时目录里编译，结束或中断时删除，前后核对没有残留。在 Windows 的 Git Bash 里运行：
#   build-installer.sh            编译，结果（Installer.app，临时签名）存到 WSL 的 ~/unixnu/apps/out
#   build-installer.sh check      查看 MacBook 上有没有本脚本的临时目录
# 环境变量：PAD_SSH 为 MacBook 的 SSH 主机名；WORK 为 WSL 里的工作目录（默认 ~/unixnu），OUT 是其中的结果目录。
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
export MSYS_NO_PATHCONV=1
MAC=${PAD_SSH:-t870-mac}
WORK=${WORK:-\$HOME/unixnu}
OUT=${OUT:-$WORK/apps/out}
linux() { wsl -d Ubuntu-26.04 -- bash -c "$1"; }
mac() { ssh -o BatchMode=yes "$MAC" "$1"; }

# 在 MacBook 上执行：标准输入是源码（tar），标准输出是结果（tar）。env -i 去掉原来的环境，缓存都指到临时目录里。
# 整段要放进一对单引号里，所以里面不能再有单引号；真正的编译步骤在 on-mac.sh
read -r -d '' ON_MAC <<'M' || true
set -euo pipefail
work=$(mktemp -d "${TMPDIR:-/tmp}/t870-installer.XXXXXX")
clean() { cd /; chmod -R u+w "${work:?}" 2> /dev/null || true; rm -rf "${work:?}"; }
trap clean EXIT
trap "exit 1" HUP INT TERM PIPE
work=$(cd "$work" && pwd -P)
mkdir "$work/src" "$work/home" "$work/tmp" "$work/cache"
tar -xzf - -C "$work/src"
cd "$work/src"
env -i HOME="$work/home" CFFIXED_USER_HOME="$work/home" TMPDIR="$work/tmp" XDG_CACHE_HOME="$work/cache" CLANG_MODULE_CACHE_PATH="$work/cache/clang" \
  COPYFILE_DISABLE=1 DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer PATH=/usr/bin:/bin:/usr/sbin:/sbin LANG=en_US.UTF-8 \
  /bin/bash on-mac.sh < /dev/null
M

names() { mac 'for d in "$TMPDIR" /tmp "$HOME"; do ls -A "$d" 2>/dev/null | sed "s|^|${d%/}/|"; done' | sort -u; }

case ${1:-build} in
  check) names | grep -i 't870-installer' || echo "没有残留"; ;;
  build)
    before=$(names); status=0
    linux "mkdir -p $OUT"
    tar -czf - -C src/apps Installer on-mac.sh | mac "bash -c '$ON_MAC'" | linux "tar -xf - -C $OUT" || status=$?
    after=$(names)
    new=$(comm -13 <(echo "$before") <(echo "$after")); [ -z "$new" ] && echo "MacBook 上没有留下新的文件" || echo "这段时间 MacBook 上新出现的：$new"
    [ $status = 0 ] && linux "ls -la $OUT/Installer.app" || { echo "编译失败"; exit 1; }
    ;;
  *) sed -n '2,9p' "$0"; exit 2 ;;
esac
