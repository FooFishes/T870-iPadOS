#!/usr/bin/env bash
# build.sh 的测试，由 run.sh 运行。UniXNU、固件编译和 git 都换成假的，只看检查、参数、清单和默认目录。
# 用法：build_test.sh [另一份 src 目录]
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
src=$(cd "${1:-$here/../..}" && pwd)
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
total=0 failed=0
export HOME=$work/home IPADOS=$work/repo CALLS=$work/calls
unset WORK CORE UEFI VENV OUT_DIR PLUGIN CLOCK_OFFSET UNIXNU_DEVICE WIRELESS
core=$HOME/unixnu/UniXNU out=$HOME/unixnu/boot plugin=$HOME/unixnu/metal/out/NativeAdrenoMetal.bundle
build=$core/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi

mkdir -p "$IPADOS"/{src/device/{dts,package},src/metal,src/kernel/patches,t870/firmware/boot} "$core"/{scripts,out/ipsw/21H461} \
  "$build"/{kernel,payload,boot} "$HOME"/unixnu/{Mu-Silicium/Resources/Configs,uefi-venv/bin} "$plugin"
cp -r "$src/uefi" "$src/kernel" "$IPADOS/src/"; cp "$src/device/board.toml" "$IPADOS/src/device/"
echo patch > "$IPADOS/src/kernel/patches/one.patch"; echo dtb > "$IPADOS/t870/firmware/boot/base.dtb"
echo plugin > "$plugin/code"; echo driver > "$IPADOS/src/device/package/driver.c"; echo dts > "$IPADOS/src/device/dts/a.dts"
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
  "build kernel")
    [ -z "${KERNEL_FAILS:-}" ] || exit 1
    echo inputs > "$BUILD_AT/xnu-inputs.json"; echo patches > "$BUILD_AT/xnu-patches.list"
    python3 "$HERE/fake_kernel.py" "$BUILD_AT/kernel/kernel.macho" ${WITHOUT:-} ;;
  "build firmware") echo firmware >> "$CALLS" ;;
  "build payload")
    echo payload >> "$CALLS"
    [ -z "${PAYLOAD_FAILS:-}" ] || { echo "payload error"; exit 1; }
    python3 - "${UNIXNU_DEVICE:-$IPADOS/src/device}/board.toml" "$BUILD_AT/payload/payload" <<'P'
import hashlib, json, os, sys, tomllib
line = " ".join(tomllib.load(open(sys.argv[1], "rb"))["payload"]["kernel_args"]) + os.environ.get("PACK_EXTRA", "")
kernel = os.environ.get("KERNEL_IS") or hashlib.sha256(open(os.environ["BUILD_AT"] + "/kernel/kernel.macho", "rb").read()).hexdigest()
json.dump({"kernel_args": line, "kernel_sha256": kernel}, open(sys.argv[2] + ".json", "w")); open(sys.argv[2] + ".img", "w").write(line)
P
    ;;
  bootimg*) cp "$BUILD_AT/payload/payload.img" "$BUILD_AT/boot/boot.img"; echo "  \"fd_sha256\": \"$(date +%N | sha256sum | cut -c1-64)\"," > "$BUILD_AT/boot/boot.json"; echo packed ;;
  *) exit 9 ;;
esac
U
chmod +x "$HOME/unixnu/uefi-venv/bin/git" "$core/unixnu"
export BUILD_AT=$build HERE=$here

# 用真正的 src/kernel/build.sh，只有 unixnu 是假的。参数是这个内核里没有的内容
kernel() { mkdir -p "$IPADOS/third-party/xnu-listings"; touch "$IPADOS/third-party/xnu-listings/xnu-a.json"; WITHOUT="$*" PATH=$HOME/unixnu/uefi-venv/bin:$PATH bash "$IPADOS/src/kernel/build.sh" build > "$work/kernel.txt" 2>&1; }
kernel || { cat "$work/kernel.txt"; exit 1; }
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
# 日用镜像：启动参数打开的功能，内核里都要真的有
for part in =wifi.amss wifi.m3 =bluetooth.settings gpu.sqe =dsp.adsp dsp.files; do
  kernel "$part"; run daily
  expect "日用镜像缺少 $part" refused
  expect "缺少 $part 在编译固件之前发现" early
  expect "说明缺少的是 $part" grep -q "${part#=}" "$work/out"
done
kernel dsp.files; run boot '"gts7l-dsp=8"'
expect "测试镜像缺少固件时照样打包" ok
expect "测试镜像缺少固件时有提醒" grep -q "注意：.*dsp.files" "$work/out"
kernel wifi.{amss,m3,board,regdb} =bluetooth.patch =bluetooth.settings; run daily
expect "没有无线驱动的内核不能做日用镜像" refused
WIRELESS=none run daily
expect "写明不要无线" ok
expect "不要无线时不打开这两个驱动，其余参数都在" eval '! has gts7l-wifi=1 && ! has gts7l-bluetooth=2 && has gts7l-gpu=10 && has gts7l-cpufreq=6 && has gts7l-restart-menu=1'
kernel
echo changed > "$IPADOS/src/device/package/driver.c"; run daily
expect "内核编译之后又改了驱动" refused
kernel; run daily
expect "重新编译之后" ok
KERNEL_FAILS=1 kernel || true; run daily
expect "最近一次编译内核失败，留下的是旧内核" refused
kernel
KERNEL_IS=0123 run daily
expect "载荷里的不是这个内核" refused
run daily; cp "$out/boot.img" "$work/a.img"; cp "$out/boot.manifest" "$work/a.manifest"
expect "清单里有驱动的固件、内核的源码和 UEFI" eval 'listed "^内含 wifi.amss 81 [0-9a-f]" && listed "^源码 内核 [0-9a-f]" && listed "^UEFI [0-9a-f]\{64\}" && listed "^构建 [0-9a-f]"'
same() { python3 -B "$IPADOS/src/uefi/manifest.py" same "$work/a.img" "$out/boot.img" > "$work/out" 2>&1; }
run boot '"autoreset=300", "gts7l-ufs=2"'
expect "只换启动参数的两份镜像是同一次构建" same
rm "$build/xnu-patches.list"; run boot '"autoreset=300"'
expect "清单里少了一项，不能用来比较" eval '! same'
echo again > "$IPADOS/src/device/package/driver.c"; kernel dsp.slpi; run boot '"autoreset=300"'
expect "换了内核就不是同一次构建" eval '! same'
kernel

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
