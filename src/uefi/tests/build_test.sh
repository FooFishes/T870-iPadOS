#!/usr/bin/env bash
# build.sh 的测试，由 run.sh 运行。UniXNU、固件编译和 git 都换成假的，只看检查、参数、清单和默认目录。
# 用法：build_test.sh [另一份 src 目录]
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
src=$(cd "${1:-$here/../..}" && pwd)
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
total=0 failed=0
export HOME=$work/home IPADOS=$work/repo CALLS=$work/calls
unset WORK CORE UEFI VENV OUT_DIR PLUGIN CLOCK_OFFSET UNIXNU_DEVICE
core=$HOME/unixnu/UniXNU out=$HOME/unixnu/boot plugin=$HOME/unixnu/metal/out/NativeAdrenoMetal.bundle
build=$core/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi

mkdir -p "$IPADOS"/{src/device,src/metal,src/kernel/patches,t870/firmware/boot} "$core"/{scripts,out/ipsw/21H461} \
  "$build"/{kernel,payload,boot} "$HOME"/unixnu/{Mu-Silicium/Resources/Configs,uefi-venv/bin} "$plugin"
cp -r "$src/uefi" "$IPADOS/src/"; cp "$src/device/board.toml" "$IPADOS/src/device/"
echo patch > "$IPADOS/src/kernel/patches/one.patch"; echo dtb > "$IPADOS/t870/firmware/boot/base.dtb"
echo kernel > "$build/kernel/kernel.macho"; echo plugin > "$plugin/code"
touch "$core"/out/ipsw/21H461/044-760{34,40}-038.dmg.trustcache
echo 'import sys; open(sys.argv[2], "w").write("trust")' > "$IPADOS/src/metal/trust.py"
echo 'import sys; open(sys.argv[1], "w").write(" ".join(p.rsplit("/", 1)[1] for p in sys.argv[2:]))' > "$core/scripts/bundle-ipsw-trust.py"
cat > "$HOME/unixnu/uefi-venv/bin/git" <<'G'
#!/bin/bash
case "$*" in
  *"rev-parse HEAD"*) echo "${HEAD_IS:-e97f9b034687e383eb9404bf27517bfb4445e5ec}" ;;
  *"apply --reverse --check"*) [ -z "${UNPATCHED:-}" ] ;;
  *) exit 9 ;;
esac
G
cat > "$core/unixnu" <<'U'
#!/bin/bash
case "$1 ${2:-}" in
  defconfig*) ;;
  "build firmware") echo firmware >> "$CALLS" ;;
  "build payload")
    echo payload >> "$CALLS"
    [ -z "${PAYLOAD_FAILS:-}" ] || { echo "payload error"; exit 1; }
    python3 - "${UNIXNU_DEVICE:-$IPADOS/src/device}/board.toml" "$BUILD_AT/payload/payload" <<'P'
import json, os, sys, tomllib
line = " ".join(tomllib.load(open(sys.argv[1], "rb"))["payload"]["kernel_args"]) + os.environ.get("PACK_EXTRA", "")
json.dump({"kernel_args": line}, open(sys.argv[2] + ".json", "w")); open(sys.argv[2] + ".img", "w").write(line)
P
    ;;
  bootimg*) cp "$BUILD_AT/payload/payload.img" "$BUILD_AT/boot/boot.img"; echo packed ;;
  *) exit 9 ;;
esac
U
chmod +x "$HOME/unixnu/uefi-venv/bin/git" "$core/unixnu"
export BUILD_AT=$build

run() { status=0; : > "$CALLS"; rm -rf "$out"; bash "$IPADOS/src/uefi/build.sh" "$@" > "$work/out" 2>&1 < /dev/null || status=$?; }
expect() { local what=$1; shift; total=$((total + 1)); if ! "$@"; then failed=$((failed + 1)); echo "失败：$what"; sed 's/^/    /' "$work/out" | tail -5; fi; }
ok() { [ $status = 0 ] && [ -s "$out/boot.img" ]; }
refused() { [ $status != 0 ] && [ ! -e "$out/boot.img" ] && [ ! -e "$out/boot.manifest" ]; }
early() { [ ! -s "$CALLS" ]; }                                    # 还没有开始编译固件
once() { [ "$(tr ' ' '\n' < "$out/boot.img" | sed 's/=.*//' | sort | uniq -d)" = "" ]; }
has() { [[ " $(cat "$out/boot.img") " = *" $1 "* ]]; }
listed() { grep -q -- "$1" "$out/boot.manifest" 2> /dev/null; }

run daily
expect "日用镜像，目录都用默认的 ~/unixnu" ok
expect "日用镜像里每个参数只出现一次" once
expect "日用镜像的背光参数以日用的为准" has gts7l-backlight=4
expect "日用镜像没有自动重启" eval '! grep -q autoreset "$out/boot.img"'
expect "清单里有镜像的摘要" listed "^镜像 boot.img $(sha256sum < "$out/boot.img" 2> /dev/null | cut -c1-64)"
expect "清单里的参数与镜像一致" listed "^内核参数 $(cat "$out/boot.img" 2> /dev/null)$"
expect "清单里有补丁、信任列表和插件" eval 'listed "one.patch .*已打上" && listed "^文件 plugin.trustcache [0-9a-f]" && listed "^插件 NativeAdrenoMetal.bundle [0-9a-f]"'
CLOCK_OFFSET=1234 run daily
expect "时钟参数" has gts7l-clock=1234
run boot '"autoreset=150", "gts7l-ufs=2", "-v", "gts7l-ufs=0", "-v"'
expect "后面的参数代替前面的" ok
expect "重复的参数只留最后一个" eval 'once && has gts7l-ufs=0 && has -v'
run boot
expect "不给参数" ok
expect "不给参数时用默认的测试参数" eval 'once && has autoreset=60'

mv "$plugin" "$plugin.away"
run daily
expect "日用镜像缺少 Metal 插件" refused
expect "缺少插件在编译固件之前发现" early
PLUGIN=none run daily
expect "明确不要插件" ok
expect "清单里写明没有插件" listed "^插件 没有"
run boot
expect "测试镜像可以没有插件" ok
PLUGIN=$plugin run boot
expect "指定的插件不存在" refused
mv "$plugin.away" "$plugin"

run boot '"a=*"'
expect "不能用的参数" refused
expect "不能用的参数在编译固件之前发现" early
UNPATCHED=1 run daily
expect "补丁没有打上" refused
HEAD_IS=0123456789 run daily
expect "固件源码的版本不对" refused
mv "$build/kernel/kernel.macho" "$work/kernel"; run daily; mv "$work/kernel" "$build/kernel/kernel.macho"
expect "没有内核" refused
PAYLOAD_FAILS=1 run daily
expect "打包失败" refused
expect "打包失败时显示原因" grep -q "payload error" "$work/out"
PACK_EXTRA=" gts7l-ufs=1" run daily
expect "打进去的参数有重复" refused
PACK_EXTRA=" other=1" run daily
expect "打进去的参数与设备层不同" refused
sed -i 's/^kernel_args = \["serial=3", /&"serial=1", /' "$IPADOS/src/device/board.toml"; run boot
expect "设备层自己的参数重复" refused
echo "build.sh：$total 项，$failed 项失败"
[ "$failed" = 0 ]
