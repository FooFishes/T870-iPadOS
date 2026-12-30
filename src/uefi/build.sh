#!/usr/bin/env bash
# 在 WSL 里编译自己的 UEFI，并打包 boot 镜像。只做编译，不接触平板。
#   build.sh setup   取 Mu-Silicium 和 EDK2 子模块，打补丁
#   build.sh boot    编译固件，打包 payload 和真机用的 boot 镜像
#   build.sh daily   同 boot，内核参数是真机验证过的一整套，不自动重启，平时使用
#   build.sh qemu [内核参数...]  编译 QEMU 测试版并运行，每个参数是一项测试；SECONDS_TO_RUN 为运行秒数
#   build.sh root [内核参数]     编译 QEMU 测试版，从 SYSTEM_DISK（src/system/make-disk.py 的输出）启动
# 镜像旁边有一份同名的 .manifest：源码和补丁的版本、内核参数、每个入包文件的 SHA-256，最后一行“构建”合成一个摘要。
# manifest.py same 镜像 镜像 核对两份镜像是不是出自同一次构建
# 环境变量：WORK 是工作目录（默认 ~/unixnu），下面几项默认都在里面：
#           CORE 是 src/kernel/build.sh 编译好内核的 UniXNU 目录，UEFI 是 Mu-Silicium 目录，
#           VENV 是装有 edk2-pytool 的 Python 环境，OUT_DIR 存放结果，
#           PLUGIN 是 src/metal/build-plugin.sh 编译的 Metal 插件；daily 必须有它，确实不要时写 PLUGIN=none
#           WIRELESS=none 使 daily 不打开 Wi-Fi 和蓝牙，供没有无线驱动或固件的内核测试其余部分
#           CLOCK_OFFSET 是平板时钟芯片的读数与 UTC 秒数之差（daily 用，见 gts7l-clock）
# 系统软件包：nasm acpica-tools uuid-dev mtools device-tree-compiler clang lld llvm；QEMU 测试另需 qemu-system-arm
set -euo pipefail

IPADOS=${IPADOS:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}
WORK=${WORK:-$HOME/unixnu}
CORE=${CORE:-$WORK/UniXNU}
UEFI=${UEFI:-$WORK/Mu-Silicium}
VENV=${VENV:-$WORK/uefi-venv}
OUT_DIR=${OUT_DIR:-$WORK/boot}
asked=${PLUGIN:-}
PLUGIN=${PLUGIN:-$WORK/metal/out/NativeAdrenoMetal.bundle}
JOBS=${JOBS:-24}
UEFI_REV=e97f9b0
DTB=$IPADOS/t870/firmware/boot/base.dtb
SEED=$IPADOS/t870/firmware/boot/chip-seed
BUILD=$CORE/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi
CAMERA_TRUST=$BUILD/tree/build/gts7l-camera/plugin/camera.trustcache   # build-gts7l-camera.py 和内核一起生成
# 每一项都在真机上单独验证过，含义见 src/device/README.md
DAILY_ARGS='"ps-hold=0xc264000", "gts7l-pmgr=1", "gts7l-ufs=2", "gts7l-touch=1", "gts7l-gpu=10", "gpu-prime=0", "fb-gpu=1", "gts7l-power=1", "gts7l-health=30", "gts7l-last=1", "gts7l-wifi=1", "gts7l-bluetooth=2", "gts7l-cpufreq=6", "gts7l-memory-bus=1", "kern.swap_all_apps=1", "vm_compressor=4", "gts7l-swap=1", "gts7l-flip=3", "gts7l-watchdog=30", "gts7l-backlight=4", "gts7l-dsp=8", "gts7l-dsp-use=3", "gts7l-motion=1", "gts7l-pen=4", "gts7l-mic=8", "gts7l-audio-out=1", "gts7l-late=30", "gts7l-shutdown-keep=1", "gts7l-shutdown=45", "gts7l-poweroff=2", "gts7l-restart-menu=1"'
QEMU_DEFAULT_ARGS='"autoreset=30", "gts7l-pmgr=1", "gts7l-ufs=0"'
export NO_COLOR=1 CLANG_BIN=${CLANG_BIN:-/usr/bin} PATH=$VENV/bin:$PATH

setup() {
  if [ ! -d "$UEFI" ]; then
    git clone -q --filter=blob:none https://github.com/Project-Silicium/Mu-Silicium "$UEFI"
    git -C "$UEFI" checkout -q "$UEFI_REV"
  fi
  git -C "$UEFI" submodule update --init --depth 1 -q Common/Mu Common/Mu_OEM_Sample Mu_Basecore Silicium-ACPI
  git -C "$UEFI/Mu_Basecore" submodule update --init --depth 1 -q \
    BaseTools/Source/C/BrotliCompress/brotli MdeModulePkg/Library/BrotliCustomDecompressLib/brotli \
    MdePkg/Library/BaseFdtLib/libfdt MdePkg/Library/MipiSysTLib/mipisyst
  local p
  for p in "$IPADOS"/src/uefi/patches/*.patch; do
    git -C "$UEFI" apply --reverse --check "$p" 2>/dev/null || git -C "$UEFI" apply "$p"
  done
  [ -d "$VENV" ] || { python3 -m venv "$VENV" && "$VENV/bin/pip" install -q -r "$UEFI/pip-requirements.txt"; }
}

manifest_tool() { python3 -B "$IPADOS/src/uefi/manifest.py" "$@"; }
device() { echo "${UNIXNU_DEVICE:-$IPADOS/src/device}"; }

# 打包之前先确认该有的都在：编译固件要几分钟，不等到最后才发现。
# $1 是 daily 时，启动参数打开的功能必须都在内核里；是 boot 时只提醒；QEMU 没有这些硬件，不看
ready() {
  local p args problems=
  [ "$(git -C "$UEFI" rev-parse HEAD 2> /dev/null | cut -c1-${#UEFI_REV})" = "$UEFI_REV" ] || { echo "$UEFI 不是 $UEFI_REV，先运行 build.sh setup"; exit 1; }
  for p in "$IPADOS"/src/uefi/patches/*.patch; do
    git -C "$UEFI" apply --reverse --check "$p" 2> /dev/null || { echo "${p##*/} 没有打上，先运行 build.sh setup"; exit 1; }
  done
  [ -s "$BUILD/kernel/kernel.macho" ] || { echo "没有编译好的内核，先运行 src/kernel/build.sh"; exit 1; }
  [ -s "$DTB" ] || { echo "先运行 src/uefi/select-dtb.py 生成 $DTB"; exit 1; }
  [ -d "$PLUGIN" ] || [ "$PLUGIN" = none ] || [ -z "$asked" ] || { echo "没有 Metal 插件 $PLUGIN。确实不要时写 PLUGIN=none"; exit 1; }
  [ ! -d "$PLUGIN" ] || python3 -B "$IPADOS/src/metal/trust.py" "$PLUGIN" "$OUT_DIR/plugin.trustcache" > /dev/null
  args=$(python3 -B "$IPADOS/src/uefi/kernel-args.py" check "$(device)/board.toml")
  [ -n "${1:-}" ] || return 0
  problems=$(manifest_tool check "$BUILD/kernel/kernel.macho" "$(device)" "$args") || problems=${problems:-不能检查内核里的内容}
  [[ " $args" != *" gts7l-camera="[1-9]* ]] || [ -s "$CAMERA_TRUST" ] || problems+=$'\n'"没有相机插件的信任列表 $CAMERA_TRUST"
  [ -n "$problems" ] || return 0
  [ "$1" != daily ] || { echo "$problems"; exit 1; }
  echo "注意：$problems"
}

firmware() {
  # UniXNU 从 Mu-Silicium 目录里读取配置和平台包
  mkdir -p "$UEFI/Platforms/Samsung/gts7lwifiPkg"
  rsync -a --delete "$IPADOS/src/uefi/Platforms/Samsung/gts7lwifiPkg/" "$UEFI/Platforms/Samsung/gts7lwifiPkg/"
  cp "$IPADOS/src/uefi/Resources/Configs/gts7lwifi.toml" "$UEFI/Resources/Configs/"
  cd "$CORE"
  ./unixnu defconfig gts7lwifi_defconfig > /dev/null
  UNIXNU_FIRMWARE_DEFINES=$1 ./unixnu build firmware --uefi "$UEFI" --edk2 "$UEFI/Mu_Basecore" -j "$JOBS" > "$OUT_DIR/firmware.txt" 2>&1 || {
    grep -E ': error|error [0-9A-F]{4}' "$BUILD/logs/firmware.log" | head -20
    exit 1
  }
}

pack() {
  rm -f "$OUT_DIR/$1" "$OUT_DIR/${1%.img}.manifest" "$OUT_DIR/payload.txt"   # 中途失败时不留下上一次的结果
  # 系统需要一个设备唯一编号；用随机数，不用真实的芯片编号
  [ -s "$SEED" ] || head -c 4 /dev/urandom | od -An -tx1 | tr -d ' ' > "$SEED"
  # Apple 固件自带的信任列表，内核据此认可系统程序。payload 步骤会核对它的 SHA-256
  local trust="$OUT_DIR/trustcache.bundle" ipsw=$CORE/out/ipsw/21H461
  [ -f "$ipsw/044-76034-038.dmg.trustcache" ] || ./unixnu ipsw fetch > "$OUT_DIR/ipsw.txt" 2>&1
  # 自己编译的 Metal 插件另加一份列表，Apple 的两份不变。总表的 SHA-256 因此不再固定，要用 --owner-trust-cache 传入
  local option=--trust-cache own=()
  if [ -d "$PLUGIN" ]; then option=--owner-trust-cache own=("$OUT_DIR/plugin.trustcache"); fi
  # 使用者确认过的第三方应用的信任列表（CDHash），由 src/system/ipa.py / make-data.py --ipa 生成。
  # 作为启动时的工程(engineering)模块加载，与 Metal 插件同一机制；在内核锁定内存之前装入。
  # 运行时无法再加（锁定后信任表只读，见 PROGRESS）。存在才加入，不影响没有它的构建。
  if [ -f "$OUT_DIR/apps.trustcache" ]; then
    option=--owner-trust-cache; own+=("$OUT_DIR/apps.trustcache")
  fi
  if [ -s "$CAMERA_TRUST" ]; then option=--owner-trust-cache own+=("$CAMERA_TRUST"); fi
  # App Cryptex 的镜像编译在内核里，它的信任列表也从同一个内核里取，见 src/kernel/app-cryptex.py
  manifest_tool extract "$BUILD/kernel/kernel.macho" app.trust "$OUT_DIR/app-cryptex.trustcache"
  if [ -s "$OUT_DIR/app-cryptex.trustcache" ]; then option=--owner-trust-cache own+=("$OUT_DIR/app-cryptex.trustcache"); fi
  python3 scripts/bundle-ipsw-trust.py "$trust" "$ipsw/044-76040-038.dmg.trustcache" "$ipsw/044-76034-038.dmg.trustcache" "${own[@]}" > /dev/null
  ./unixnu build payload "$option" "$trust" --unique-chip-id "$(cat "$SEED")" --uefi "$UEFI" --edk2 "$UEFI/Mu_Basecore" > "$OUT_DIR/payload.txt" 2>&1 || {
    tail -5 "$OUT_DIR/payload.txt"
    exit 1
  }
  # 真正打进去的参数要和设备层的一样，每个只出现一次
  local wanted packed
  wanted=$(python3 -B "$IPADOS/src/uefi/kernel-args.py" check "$(device)/board.toml")
  packed=$(python3 -B "$IPADOS/src/uefi/kernel-args.py" check "$BUILD/payload/payload.json")
  [ "$packed" = "$wanted" ] || { printf '打包的内核参数不对：\n%s\n应当是：\n%s\n' "$packed" "$wanted"; exit 1; }
  manifest_tool packed "$BUILD/payload/payload.json" "$BUILD/kernel/kernel.macho"
  ./unixnu bootimg --uefi "$UEFI" --edk2 "$UEFI/Mu_Basecore" --dtb "$DTB" 2>&1 | tail -1
  cp "$BUILD/boot/boot.img" "$OUT_DIR/$1"
  manifest "$OUT_DIR/$1" "$packed" "$trust" "${own[@]}" | manifest_tool seal > "$OUT_DIR/${1%.img}.manifest"
  tail -1 "$OUT_DIR/${1%.img}.manifest"
  sha256sum "$OUT_DIR/$1"
}

# 目录里全部文件的名字和内容合成一个摘要。仓库在 WSL 里不一定能用 git，所以不用提交号
tree() { (cd "$1" && find . -type f -print0 | LC_ALL=C sort -z | xargs -0 -r sha256sum) | sha256sum | cut -c1-64; }

# 这个镜像由什么做成，出问题时先对照它
manifest() { # 镜像 内核参数 信任列表 自己的信任列表…
  local p repo state
  echo "镜像 ${1##*/} $(sha256sum < "$1" | cut -c1-64)"
  echo "内核参数 $2"
  echo "UniXNU $(git -C "$CORE" rev-parse HEAD)"
  echo "Mu-Silicium $(git -C "$UEFI" rev-parse HEAD)"
  for p in "$IPADOS"/src/uefi/patches/*.patch "$IPADOS"/src/kernel/patches/*.patch; do
    [ -e "$p" ] || continue
    repo=$CORE state=没有打上
    [[ $p != */src/uefi/* ]] || repo=$UEFI
    ! git -C "$repo" apply --reverse --check "$p" 2> /dev/null || state=已打上
    echo "补丁 ${p#"$IPADOS"/} $(sha256sum < "$p" | cut -c1-64) $state"
  done
  # 内核在这之前编译，它当时用的源码记在 build.txt 里，XNU 补丁由 UniXNU 记在下面的前两个文件里
  sed -n 's/^源码 /源码 内核 /p' "$BUILD/kernel/build.txt" 2> /dev/null || echo "源码 内核 没有记录"
  echo "源码 设备树和设置 $({ sed '/^kernel_args = /d' "$(device)/board.toml"; tree "$(device)/dts"; } | sha256sum | cut -c1-64)"
  echo "源码 src/uefi/Platforms $(tree "$IPADOS/src/uefi/Platforms")"
  sed -n 's/^ *"fd_sha256": "\([0-9a-f]*\)".*/UEFI \1/p' "$BUILD/boot/boot.json"
  manifest_tool contents "$BUILD/kernel/kernel.macho" | sed 's/^/内含 /'
  for p in "$BUILD/xnu-inputs.json" "$BUILD/xnu-patches.list" "$BUILD/kernel/kernel.macho" "$BUILD/payload/payload.img" "$DTB" "${@:3}"; do
    if [ -f "$p" ]; then echo "文件 ${p##*/} $(sha256sum < "$p" | cut -c1-64)"; else echo "文件 ${p##*/} 没有"; fi
  done
  if [ -d "$PLUGIN" ]; then echo "插件 ${PLUGIN##*/} $(tree "$PLUGIN")"; else echo "插件 没有"; fi
}

# 把设备层副本里默认的测试参数换成 $1，同名的以后面的为准
kernel_args() { python3 -B "$IPADOS/src/uefi/kernel-args.py" merge "$OUT_DIR/device/board.toml" "$1"; }

# QEMU 的中断控制器、CPU 编号和 UFS 控制器与真机不同，用一份只改了这几处的设备层副本
qemu_device() {
  rm -rf "$OUT_DIR/device"
  cp -r "$IPADOS/src/device" "$OUT_DIR/device"
  {
    echo '&ufs { compatible = "jedec,ufs-2.0"; reg = <0 0x10000000 0 0x1000>; };'
    echo '&gic { reg = <0 0x8000000 0 0x10000>, <0 0x80a0000 0 0x100000>; };'
    echo '/ { cpus {'
    for i in 1 2 3 4 5 6 7; do echo "cpu@${i}00 { reg = <0 $i>; };"; done
    echo '}; };'
  } >> "$OUT_DIR/device/dts/gts7lwifi.dts"
  # QEMU 没有 PS_HOLD，重启走 PSCI。其余测试参数由 QEMU_ARGS 给出
  kernel_args "${QEMU_ARGS:-$QEMU_DEFAULT_ARGS}"
  export UNIXNU_DEVICE=$OUT_DIR/device
}

mkdir -p "$OUT_DIR"
case ${1:-} in
  setup) setup ;;
  boot)
    # 第二个参数可以换掉默认的内核参数，例如从 iPadOS 分区启动：
    #   boot '"ps-hold=0xc264000", "autoreset=150", "gts7l-pmgr=1", "gts7l-ufs=2"'
    rm -f "$OUT_DIR/boot.img"
    if [ -n "${2:-}" ]; then
      rm -rf "$OUT_DIR/device"
      cp -r "$IPADOS/src/device" "$OUT_DIR/device"
      kernel_args "$2"
      export UNIXNU_DEVICE=$OUT_DIR/device
    fi
    ready "${3:-boot}"; firmware QEMU_TEST=0; pack boot.img
    ;;
  daily)
    [ "${WIRELESS:-}" != none ] || DAILY_ARGS=$(sed 's/"gts7l-\(wifi\|bluetooth\)=[^"]*", //g' <<< "$DAILY_ARGS")
    PLUGIN=$PLUGIN exec bash "$0" boot "$DAILY_ARGS${CLOCK_OFFSET:+, \"gts7l-clock=$CLOCK_OFFSET\"}" daily
    ;;
  qemu)
    # 每个参数是一项测试的内核参数，不给时用默认参数。先依次打包，再同时运行
    qemu_device; ready; firmware QEMU_TEST=1
    [ $# -gt 1 ] || set -- qemu "$QEMU_DEFAULT_ARGS"
    shift
    n=0
    for QEMU_ARGS in "$@"; do n=$((n + 1)); qemu_device; pack "boot-qemu$n.img"; done
    python3 "$IPADOS/src/device/package/Gts7lUfs/tests/qemu/make-disk.py" "$OUT_DIR/ufs.img"
    for n in $(seq $n); do
      cp "$OUT_DIR/ufs.img" "$OUT_DIR/ufs$n.img"
      python3 "$IPADOS/src/uefi/qemu/run.py" "$OUT_DIR/boot-qemu$n.img" "$OUT_DIR/qemu$n" --seconds "${SECONDS_TO_RUN:-60}" \
        --kernel "$BUILD/kernel/kernel.macho" --ufs "$OUT_DIR/ufs$n.img" > "$OUT_DIR/qemu$n.txt" 2>&1 &
    done
    wait
    for n in $(seq $n); do
      echo "== 测试 $n"; cat "$OUT_DIR/qemu$n.txt"
      cmp "$OUT_DIR/ufs.img" "$OUT_DIR/ufs$n.img" && echo "测试盘没有被改动"
    done
    ;;
  root)
    # 用 make-disk.py 生成的系统盘启动一次，内核参数由第二个参数追加
    qemu_device; ready; firmware QEMU_TEST=1
    # QEMU 的虚拟核心会被宿主机暂停，所以放宽自旋锁的超时；真机用默认值
    QEMU_ARGS='"autoreset=0", "gts7l-pmgr=1", "gts7l-ufs=2", "ml-timeout-ticket-lock-scale=100", "ml-timeout-lock-scale=100"'${2:+, $2}; qemu_device; pack boot-root.img
    before=$(stat -c '%Y %s' "$SYSTEM_DISK")
    python3 "$IPADOS/src/uefi/qemu/run.py" "$OUT_DIR/boot-root.img" "$OUT_DIR/root" --seconds "${SECONDS_TO_RUN:-60}" --shots 10 \
      --kernel "$BUILD/kernel/kernel.macho" --ufs "$SYSTEM_DISK" --overlay $([ -f "$OUT_DIR/state.qcow2" ] && echo --state "$OUT_DIR/state.qcow2")
    [ "$before" = "$(stat -c '%Y %s' "$SYSTEM_DISK")" ] && echo "系统盘没有被改动"
    ;;
  *) sed -n '2,16s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
