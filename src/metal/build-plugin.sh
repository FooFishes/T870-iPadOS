#!/usr/bin/env bash
# 编译 iPadOS 的 Metal 插件（AdrenoMetal + metal2vulkan + Turnip）。在 Windows 的 Git Bash 里运行。
#   build-plugin.sh --list    打印下载清单，不联网
#   build-plugin.sh download  下载到 WSL。只有这一步联网
#   build-plugin.sh bridge    在 WSL 里编译 Rust 桥接库
#   build-plugin.sh plugin    在 MacBook 上编译 Turnip 和插件，结果存到 WSL 的 ~/unixnu/metal/out
#   build-plugin.sh check     查看 MacBook 上有没有本脚本的临时目录
# iPhoneOS SDK 只能在 MacBook 上使用。那里只建一个临时目录，结束或中断时删除，前后核对没有残留。
# 环境变量：PAD_SSH 为 MacBook 的 SSH 主机名；METAL、CORE 见 prepare.sh；SYMBOLS=1 时同时传回调试符号
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
export MSYS_NO_PATHCONV=1

MAC=${PAD_SSH:-t870-mac}
linux() { wsl -d Ubuntu-26.04 -- env ${METAL:+"METAL=$METAL"} ${CORE:+"CORE=$CORE"} bash src/metal/prepare.sh "$1"; }
mac() { ssh -o BatchMode=yes "$MAC" "$1"; }

# 在 MacBook 上执行：标准输入是 prepare.sh input，标准输出是插件（tar）。
# env -i 去掉原来的环境，再把主目录、临时目录和各种缓存都指到临时目录里。不使用 xcrun 的查找缓存，它存放在用户目录
read -r -d '' ON_MAC <<'M' || true
set -euo pipefail
work=$(mktemp -d "${TMPDIR:-/tmp}/t870-metal.XXXXXX")
clean() { cd /; chmod -R u+w "${work:?}" 2> /dev/null || true; rm -rf "${work:?}"; }
trap clean EXIT
trap "exit 1" HUP INT TERM PIPE
work=$(cd "$work" && pwd -P)
mkdir "$work/tree" "$work/home" "$work/tmp" "$work/cache"
tar -xzf - -C "$work/tree"
cd "$work/tree"
caffeinate -i env -i WORK="$work" HOME="$work/home" CFFIXED_USER_HOME="$work/home" TMPDIR="$work/tmp" XDG_CACHE_HOME="$work/cache" \
  PIP_CACHE_DIR="$work/cache/pip" PYTHONDONTWRITEBYTECODE=1 PYTHONNOUSERSITE=1 PYTHONPYCACHEPREFIX="$work/cache/python" \
  CLANG_MODULE_CACHE_PATH="$work/cache/clang" CCACHE_DISABLE=1 COPYFILE_DISABLE=1 xcrun_nocache=1 GIT_CONFIG_NOSYSTEM=1 GIT_NO_LAZY_FETCH=1 \
  DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer PATH=/usr/bin:/bin:/usr/sbin:/sbin LANG=en_US.UTF-8 SYMBOLS=KEEP_SYMBOLS \
  /bin/bash on-mac.sh < /dev/null
M
ON_MAC=${ON_MAC//KEEP_SYMBOLS/${SYMBOLS:+1}}

# 可能留下文件的几个目录里的名字
names() {
  mac 'for d in "$TMPDIR" "$(getconf DARWIN_USER_TEMP_DIR)" "$(getconf DARWIN_USER_CACHE_DIR)" /tmp "$HOME" "$HOME/.cache" "$HOME/Library/Caches" "$HOME/Library/Developer" \
    "$HOME/Library/Developer/Xcode" "$HOME/Library/Preferences" "$HOME/Library/Logs"; do ls -A "$d" 2> /dev/null | sed "s|^|${d%/}/|"; done' | sort -u
}

plugin() {
  local before after new status=0
  before=$(names)
  linux input | mac "bash -c '$ON_MAC'" | linux output || status=$?
  after=$(names)
  new=$(comm -13 <(echo "$before") <(echo "$after"))
  if grep -qiE '/(t870-metal|xcrun|clang|com\.apple\.(python|dt)|python|pip|meson|ninja|bison|ccache|dsymutil|\.git|\.cache)' <<< "$new"; then
    echo "MacBook 上有残留："; echo "$new"; exit 1
  fi
  echo "MacBook 上没有残留"
  [ -z "$new" ] || printf '这段时间其他程序新建的项目，供核对：\n%s\n' "$new"
  return "$status"
}

case ${1:-} in
  --list) linux list ;;
  download | bridge) linux "$1" ;;
  plugin) plugin ;;
  check) names | grep t870-metal || echo "没有临时目录" ;;
  *) sed -n '2,9s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
