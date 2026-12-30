#!/usr/bin/env bash
# 在 WSL 里编译自己的 UEFI，并打包 boot 镜像。只做编译，不接触平板。
#   build.sh setup   取 Mu-Silicium 和 EDK2 子模块，打补丁
#   build.sh boot    编译固件，打包 payload 和真机用的 boot 镜像
#   build.sh daily   同 boot，内核参数是真机验证过的一整套，不自动重启，平时使用
#   build.sh qemu [内核参数...]  编译 QEMU 测试版并运行，每个参数是一项测试；SECONDS_TO_RUN 为运行秒数
#   build.sh root [内核参数]     编译 QEMU 测试版，从 SYSTEM_DISK（src/system/make-disk.py 的输出）启动
# 环境变量：CORE 是 src/kernel/build.sh 编译好内核的 UniXNU 目录，UEFI 是 Mu-Silicium 目录，
#           VENV 是装有 edk2-pytool 的 Python 环境，OUT_DIR 存放结果，
#           CLOCK_OFFSET 是平板时钟芯片的读数与 UTC 秒数之差（daily 用，见 gts7l-clock），
#           PLUGIN 是 src/metal/build-plugin.sh 编译的 Metal 插件，没有时不影响打包
# 系统软件包：nasm acpica-tools uuid-dev mtools device-tree-compiler clang lld llvm；QEMU 测试另需 qemu-system-arm
set -euo pipefail

IPADOS=${IPADOS:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}
CORE=${CORE:-$HOME/unixnu-t870/UniXNU}
UEFI=${UEFI:-$HOME/unixnu-t870/Mu-Silicium}
VENV=${VENV:-$HOME/unixnu-t870/uefi-venv}
OUT_DIR=${OUT_DIR:-$(dirname "$UEFI")/boot}
PLUGIN=${PLUGIN:-$(dirname "$UEFI")/metal/out/NativeAdrenoMetal.bundle}
JOBS=${JOBS:-24}
UEFI_REV=e97f9b0
DTB=$IPADOS/t870/firmware/boot/base.dtb
SEED=$IPADOS/t870/firmware/boot/chip-seed
BUILD=$CORE/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi
# 每一项都在真机上单独验证过，含义见 src/device/README.md
DAILY_ARGS='"ps-hold=0xc264000", "gts7l-pmgr=1", "gts7l-ufs=2", "gts7l-touch=1", "gts7l-gpu=10", "gpu-prime=0", "fb-gpu=1", "gts7l-power=1", "gts7l-health=1", "gts7l-last=1", "gts7l-wifi=1", "gts7l-bluetooth=2", "gts7l-cpufreq=6", "gts7l-memory-bus=1", "kern.swap_all_apps=1", "vm_compressor=4", "gts7l-swap=1", "gts7l-flip=3", "gts7l-watchdog=30", "gts7l-backlight=4", "gts7l-dsp=8", "gts7l-dsp-use=3", "gts7l-motion=1", "gts7l-pen=4", "gts7l-mic=8", "gts7l-audio-out=1", "gts7l-late=30", "gts7l-shutdown-keep=1", "gts7l-shutdown=45", "gts7l-poweroff=2", "gts7l-restart-menu=1"'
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
  rm -f "$OUT_DIR/$1" "$OUT_DIR/payload.txt"   # 中途失败时不留下上一次的结果
  [ -s "$DTB" ] || { echo "先运行 src/uefi/select-dtb.py 生成 $DTB"; exit 1; }
  # 系统需要一个设备唯一编号；用随机数，不用真实的芯片编号
  [ -s "$SEED" ] || head -c 4 /dev/urandom | od -An -tx1 | tr -d ' ' > "$SEED"
  # Apple 固件自带的信任列表，内核据此认可系统程序。payload 步骤会核对它的 SHA-256
  local trust="$OUT_DIR/trustcache.bundle" ipsw=$CORE/out/ipsw/21H461
  [ -f "$ipsw/044-76034-038.dmg.trustcache" ] || ./unixnu ipsw fetch > "$OUT_DIR/ipsw.txt" 2>&1
  # 自己编译的 Metal 插件另加一份列表，Apple 的两份不变。总表的 SHA-256 因此不再固定，要用 --owner-trust-cache 传入
  local option=--trust-cache own=()
  if [ -d "$PLUGIN" ]; then
    option=--owner-trust-cache own=("$OUT_DIR/plugin.trustcache")
    python3 -B "$IPADOS/src/metal/trust.py" "$PLUGIN" "${own[0]}"
  fi
  # 使用者确认过的第三方应用的信任列表（CDHash），由 src/system/ipa.py / make-data.py --ipa 生成。
  # 作为启动时的工程(engineering)模块加载，与 Metal 插件同一机制；在内核锁定内存之前装入。
  # 运行时无法再加（锁定后信任表只读，见 PROGRESS）。存在才加入，不影响没有它的构建。
  if [ -f "$OUT_DIR/apps.trustcache" ]; then
    option=--owner-trust-cache; own+=("$OUT_DIR/apps.trustcache")
  fi
  # 相机插件由 build-gts7l-camera.py 和内核一起编译，名单在旁边
  local camera=$BUILD/tree/build/gts7l-camera/plugin/camera.trustcache
  if [ -s "$camera" ]; then option=--owner-trust-cache own+=("$camera"); fi
  python3 scripts/bundle-ipsw-trust.py "$trust" "$ipsw/044-76040-038.dmg.trustcache" "$ipsw/044-76034-038.dmg.trustcache" "${own[@]}" > /dev/null
  ./unixnu build payload "$option" "$trust" --unique-chip-id "$(cat "$SEED")" --uefi "$UEFI" --edk2 "$UEFI/Mu_Basecore" > "$OUT_DIR/payload.txt" 2>&1
  ./unixnu bootimg --uefi "$UEFI" --edk2 "$UEFI/Mu_Basecore" --dtb "$DTB" 2>&1 | tail -1
  cp "$BUILD/boot/boot.img" "$OUT_DIR/$1"
  sha256sum "$OUT_DIR/$1"
}

# 把设备层副本里的测试参数换成 $1
kernel_args() {
  local default='"ps-hold=0xc264000", "autoreset=60", "gts7l-pmgr=1", "gts7l-ufs=1"'
  grep -qF "$default" "$OUT_DIR/device/board.toml"
  # 参数里可以有路径，斜杠等字符要先转义
  sed -i "s/$default/$(printf '%s' "$1" | sed 's/[\\&\/]/\\&/g')/" "$OUT_DIR/device/board.toml"
  grep -qF "$1" "$OUT_DIR/device/board.toml"
}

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
    firmware QEMU_TEST=0; pack boot.img
    ;;
  daily) exec bash "$0" boot "$DAILY_ARGS${CLOCK_OFFSET:+, \"gts7l-clock=$CLOCK_OFFSET\"}" ;;
  qemu)
    # 每个参数是一项测试的内核参数，不给时用默认参数。先依次打包，再同时运行
    qemu_device; firmware QEMU_TEST=1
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
    qemu_device; firmware QEMU_TEST=1
    # QEMU 的虚拟核心会被宿主机暂停，所以放宽自旋锁的超时；真机用默认值
    QEMU_ARGS='"autoreset=0", "gts7l-pmgr=1", "gts7l-ufs=2", "ml-timeout-ticket-lock-scale=100", "ml-timeout-lock-scale=100"'${2:+, $2}; qemu_device; pack boot-root.img
    before=$(stat -c '%Y %s' "$SYSTEM_DISK")
    python3 "$IPADOS/src/uefi/qemu/run.py" "$OUT_DIR/boot-root.img" "$OUT_DIR/root" --seconds "${SECONDS_TO_RUN:-60}" --shots 10 \
      --kernel "$BUILD/kernel/kernel.macho" --ufs "$SYSTEM_DISK" --overlay $([ -f "$OUT_DIR/state.qcow2" ] && echo --state "$OUT_DIR/state.qcow2")
    [ "$before" = "$(stat -c '%Y %s' "$SYSTEM_DISK")" ] && echo "系统盘没有被改动"
    ;;
  *) sed -n '2,13s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
