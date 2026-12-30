#!/usr/bin/env bash
# Metal 插件的 WSL 部分，由 build-plugin.sh 调用。不接触 MacBook 和平板。
#   prepare.sh list      打印下载清单，不联网
#   prepare.sh download  按清单下载并核对。只有这一步联网
#   prepare.sh bridge    编译 Rust 桥接库
#   prepare.sh input     把 MacBook 需要的文件写到标准输出（tar.gz）
#   prepare.sh output    从标准输入收取编译好的插件并核对签名
# 环境变量：WORK 是工作目录（默认 ~/unixnu），METAL 是其中编译插件的目录，CORE 是 UniXNU 目录（只读取，不修改）
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
WORK=${WORK:-$HOME/unixnu}
METAL=${METAL:-$WORK/metal}
CORE=${CORE:-$WORK/UniXNU}
TREE=$METAL/tree          # 上游脚本认定的根目录：只放编译插件要用的那部分 UniXNU
DL=$METAL/dl
M2V=$TREE/.cache/gpu-reference/metal2vulkan
MESA=$TREE/.cache/mesa-work
BRIDGE=$TREE/build/adreno-metal-bridge

# 用在哪里|文件名|字节数|SHA-256|地址
files() {
  cat <<'L'
wsl|rustc-1.98.0-x86_64-unknown-linux-gnu.tar.xz|79745456|0e37cb339f447fc44d6d781073bacacebfdc5612f2600e4c7e84c266f5f3aced|https://static.rust-lang.org/dist/rustc-1.98.0-x86_64-unknown-linux-gnu.tar.xz
wsl|cargo-1.98.0-x86_64-unknown-linux-gnu.tar.xz|11669560|2f512d170d3dd23e16ababcda32ee2e6d5172d861a7af1f504e0b1e270cafab9|https://static.rust-lang.org/dist/cargo-1.98.0-x86_64-unknown-linux-gnu.tar.xz
wsl|rust-std-1.98.0-x86_64-unknown-linux-gnu.tar.xz|30715556|f5022e6c95a5ad23cca2513dc8281200f585fa188de6370aa37b128a43f876a3|https://static.rust-lang.org/dist/rust-std-1.98.0-x86_64-unknown-linux-gnu.tar.xz
wsl|rust-std-1.98.0-aarch64-apple-ios.tar.xz|28730524|8761fb83dfa3ad3e783ac65db6ff97e183183ca5ff3b9cebc03922becccd0233|https://static.rust-lang.org/dist/rust-std-1.98.0-aarch64-apple-ios.tar.xz
mac|cpython-3.13.18+20261215-aarch64-apple-darwin-install_only_stripped.tar.gz|22986874|d48c41b0e03bb060c3a87e18b00e4b1947671fb0286fa6c9066e1637f40c82c8|https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.13.18%2B20261215-aarch64-apple-darwin-install_only_stripped.tar.gz
mac|glslang-16.7.0-macos-universal-release.tar.gz|13792898|acda3719606175cb4617ef6b510ddf5048d46b9106c7c4482c377b176cb43972|https://github.com/KhronosGroup/glslang/releases/download/16.7.0/glslang-16.7.0-macos-universal-release.tar.gz
mac|bison-3.8.2.tar.xz|2817324|9bba0214ccf7f1079c5d59210045227bcf619519840ebfa80cd3849cff5a5bf2|https://ftp.gnu.org/gnu/bison/bison-3.8.2.tar.xz
mac|meson-1.9.1-py3-none-any.whl|1030356|f824ab770c041a202f532f69e114c971918ed2daff7ea56583d80642564598d0|https://files.pythonhosted.org/packages/9c/07/b48592d325cb86682829f05216e4efb2dc881762b8f1bafb48b57442307a/meson-1.9.1-py3-none-any.whl
mac|ninja-1.13.2-py3-none-macosx_10_9_universal2.whl|306611|fd82e26c0706ad4ab88e5fdd26f3fab0a987a90f810160f6c322e752c6af298b|https://files.pythonhosted.org/packages/b5/b8/90a9518f2264637084d6199bc20c2f3fb97fefc4c474d277720150c3bd6d/ninja-1.13.2-py3-none-macosx_10_9_universal2.whl
mac|mako-1.3.10-py3-none-any.whl|78509|baef24a52fc4fc514a0887ac600f9f1cff3d82c61d4d700a1fa84d597b88db59|https://files.pythonhosted.org/packages/87/fb/99f81ac72ae23375f22b7afdb7642aba97c00a713c217124420147681a2f/mako-1.3.10-py3-none-any.whl
mac|markupsafe-3.0.4-cp313-cp313-macosx_11_0_arm64.whl|12061|73e77980c7207854f00fc4e71fb1626868d5740ab4012623d55c7a99ad122a72|https://files.pythonhosted.org/packages/ca/e0/4030bea613677e333c8a2c901fd405055f657f9d06acba5b7357984b6ef7/markupsafe-3.0.4-cp313-cp313-macosx_11_0_arm64.whl
mac|packaging-25.0-py3-none-any.whl|66469|29572ef2b1f17581046b3a2227d5c611fb25ec70ca1ba8554b24b0e69331a484|https://files.pythonhosted.org/packages/20/12/38679034af332785aac8774540895e234f4d07f7545804097de4b666afd8/packaging-25.0-py3-none-any.whl
mac|pyyaml-6.0.3-cp313-cp313-macosx_11_0_arm64.whl|173252|2283a07e2c21a2aa78d9c4442724ec1eb15f5e42a723b99cb3d822d48f5f7ad1|https://files.pythonhosted.org/packages/b1/16/95309993f1d3748cd644e02e38b75d50cbc0d9561d21f390a76242ce073f/pyyaml-6.0.3-cp313-cp313-macosx_11_0_arm64.whl
mac|ply-3.11-py2.py3-none-any.whl|49567|096f9b8350b65ebd2fd1346b12452efe5b9607f7482813ffca50c22722a807ce|https://files.pythonhosted.org/packages/a3/58/35da89ee790598a0700ea49b2a66594140f44dec458c07e8e3d4979137fc/ply-3.11-py2.py3-none-any.whl
L
}

# crates.io 上的 Rust 依赖：名称 版本 字节数。上游没有 Cargo.lock，这里固定成 2026-12-30 查到的版本，SHA-256 由 cargo 按索引核对
crates() {
  cat <<'L'
ash 0.38.0+1.3.281 457775
block-buffer 0.10.4 10538
block-buffer 0.12.3 16321
cc 1.16.0 164132
cfg-if 1.0.5 9578
cpufeatures 0.2.17 13466
cpufeatures 0.3.2 26299
crypto-common 0.1.7 9619
crypto-common 0.2.2 15449
digest 0.10.7 19557
digest 0.11.3 28955
find-msvc-tools 0.1.18 33376
generic-array 0.14.7 15950
hybrid-array 0.4.16 37092
itoa 1.0.19 16014
libc 0.2.192 866801
libloading 0.8.9 30222
memchr 2.8.4 99413
serde_core 1.0.230 62430
serde_json 1.0.157 160492
sha2 0.10.9 29271
sha2 0.11.3 33999
sha2-asm 0.6.4 12581
shlex 2.0.1 19332
typenum 1.20.1 105479
version_check 0.9.5 15554
zmij 1.0.23 28612
L
}

# 上游固定的两份源码：地址 提交
pins() {
  python3 - "${1:-$TREE}/scripts/data" <<'P'
import json, sys
translator = json.load(open(sys.argv[1] + '/gpu-metal-vulkan-inputs.json'))['translator']
mesa = json.load(open(sys.argv[1] + '/adreno-compiler-inputs.json'))['mesa']
print(translator['repository'], translator['commit'])
print(mesa['mirror'], mesa['commit'], mesa['tree'])
P
}

list() {
  echo "固定文件（下载后核对大小和 SHA-256；mac 表示要送到 MacBook 的临时目录）："
  files | awk -F'|' '{ printf "  %-3s %11d  %s\n      %s\n      sha256 %s\n", $1, $3, $2, $5, $4; n++; s += $3; if ($1 == "mac") m += $3 }
    END { printf "  共 %d 个，%.1f MB，其中送到 MacBook 的 %.1f MB\n", n, s / 1e6, m / 1e6 }'
  echo "源码（git 浅克隆，按提交号固定，服务器不给出大小，以下是估计）："
  pins "$CORE" | awk 'NR == 1 { print "  metal2vulkan  约 50 到 120 MB（展开 268 MiB）" } NR == 2 { print "  Mesa          约 100 到 150 MB（同期发布包 92 MB）" } { print "      " $1 " " $2 }'
  echo "crates.io（经 cargo）："
  crates | awk '{ printf "  %8d  %s %s\n", $3, $1, $2; n++; s += $3 } END { printf "  共 %d 个，%.1f MB，另有几 MB 索引\n", n, s / 1e6 }'
}

# 本项目对翻译层的修改（patches/metal2vulkan-*）。上游脚本用 AdrenoMetal 的提交号标识桥接库，所以在这份副本里
# 提交一次；作者和时间固定，内容相同时提交号也相同
bridge_patches() {
  local metal=$TREE/drivers/AdrenoMetal script=$TREE/scripts/build-adreno-metal-bridge.py last="'0096-consumer-worker-start.patch'," patch
  for patch in "$HERE"/patches/metal2vulkan-*.patch; do
    cp "$patch" "$metal/bridge/patches/"
    [ "$(grep -cF "$last" "$script")" = 1 ] || { echo "build-adreno-metal-bridge.py 的补丁列表变了"; exit 1; }
    sed -i "s/^\( *\)$last/&\n\1'${patch##*/}',/" "$script"
    last="'${patch##*/}',"
  done
  git -C "$metal" add -A
  GIT_AUTHOR_DATE='2026-01-01T00:00:00Z' GIT_COMMITTER_DATE='2026-01-01T00:00:00Z' \
    git -C "$metal" -c user.name=T870 -c user.email=t870@localhost commit -q -m 'T870 changes'
  # 翻译层的源码回到固定的提交，由上游脚本重新打上全部补丁
  [ ! -f "$M2V/Cargo.toml" ] || { git -C "$M2V" reset -q --hard; git -C "$M2V" clean -fdq; }
}

# 本项目对插件外层的修改（patches/adreno-metal-*）。不提交，提交号不变，改它们就不用重新编译桥接库
frontend_patches() {
  local metal=$TREE/drivers/AdrenoMetal patch
  git -C "$metal" reset -q --hard
  for patch in "$HERE"/patches/adreno-metal-*.patch; do git -C "$metal" apply "$patch"; done
  git -C "$metal" diff --quiet HEAD -- bridge shaders || { echo "patches/adreno-metal-* 不能修改 bridge 和 shaders" >&2; exit 1; }
}

# 整理一份只含编译插件所需内容的 UniXNU。AdrenoMetal 要带 git 记录，上游脚本用它的提交号标识桥接库
stage() {
  local stamp sub shared=(drivers/GopFramebuffer/NativeGOPWire.h drivers/GopFramebuffer/NativeHalfCodes.h)   # 插件引用的显示驱动头文件
  stamp=$(printf "%s\n" "${shared[@]}"; cat "$HERE"/patches/metal2vulkan-*.patch | sha256sum; git -C "$CORE" rev-parse HEAD; for sub in drivers/AdrenoMetal drivers/Adreno740 kits/AdrenoPM4; do git -C "$CORE/$sub" rev-parse HEAD; done)
  [ "$stamp" != "$(cat "$TREE/stamp" 2> /dev/null)" ] || return 0
  for sub in drivers/AdrenoMetal drivers/Adreno740 kits/AdrenoPM4; do
    [ -z "$(git -C "$CORE/$sub" status --porcelain)" ] || { echo "$CORE/$sub 有未提交的修改"; exit 1; }
    [ "$(git -C "$CORE" rev-parse "HEAD:$sub")" = "$(git -C "$CORE/$sub" rev-parse HEAD)" ] || { echo "$sub 不是 UniXNU 记录的版本"; exit 1; }
  done
  rm -rf "${TREE:?}/stamp" "${TREE:?}/scripts" "${TREE:?}/patches" "${TREE:?}/drivers" "${TREE:?}/kits"
  mkdir -p "$TREE"/{.cache,build,drivers/Adreno740,drivers/GopFramebuffer,kits/AdrenoPM4}
  for sub in "${shared[@]}"; do cp "$CORE/$sub" "$TREE/$sub"; done
  git -C "$CORE" archive HEAD scripts patches/mesa | tar -xf - -C "$TREE"
  git -C "$CORE/drivers/Adreno740" archive HEAD | tar -xf - -C "$TREE/drivers/Adreno740"
  git -C "$CORE/kits/AdrenoPM4" archive HEAD | tar -xf - -C "$TREE/kits/AdrenoPM4"
  git clone -q --no-hardlinks "$CORE/drivers/AdrenoMetal" "$TREE/drivers/AdrenoMetal"
  bridge_patches
  echo "$stamp" > "$TREE/stamp"
}

get() {
  local name=$1 bytes=$2 sha=$3 url=$4 part=$DL/$1.part
  [ ! -f "$DL/$name" ] || return 0
  curl -fsSL --retry 3 -o "$part" "$url"
  [ "$(stat -c %s "$part")" = "$bytes" ] && echo "$sha  $part" | sha256sum -c --quiet - || { echo "$name 与清单不符"; return 1; }
  mv "$part" "$DL/$name"
  echo "已下载 $name"
}

source_at() {   # 目录 地址 提交
  [ -d "$1/.git" ] || git init -q "$1"
  git -C "$1" cat-file -e "$3^{commit}" 2> /dev/null || git -C "$1" fetch -q --depth=1 "$2" "$3"
  git -C "$1" rev-parse -q --verify HEAD > /dev/null || git -C "$1" update-ref --no-deref HEAD "$3"
  [ "$(git -C "$1" rev-parse HEAD)" = "$3" ] || { echo "$1 不是固定的提交 $3"; exit 1; }
}

# Rust 只装在工作目录里。上游脚本用 rustup 的写法 cargo +1.98.0，这里去掉这个参数
rust() {
  local part
  if [ ! -x "$METAL/rust/bin/cargo" ]; then
    rm -rf "${METAL:?}/unpack"; mkdir -p "$METAL/unpack"
    for part in "$DL"/{rustc,cargo,rust-std}-1.98.0-*.tar.xz; do tar -xJf "$part" -C "$METAL/unpack"; done
    for part in "$METAL"/unpack/*/install.sh; do bash "$part" --prefix="$METAL/rust" --disable-ldconfig > /dev/null; done
    rm -rf "${METAL:?}/unpack"
  fi
  mkdir -p "$METAL/bin"
  printf '#!/bin/sh\n[ "$1" = +1.98.0 ] && shift\nexec "%s" "$@"\n' "$METAL/rust/bin/cargo" > "$METAL/bin/cargo"
  chmod +x "$METAL/bin/cargo"
  export CARGO_HOME=$METAL/cargo RUSTC=$METAL/rust/bin/rustc
}

bridge_script() {
  mkdir -p "$METAL/bin"
  ln -sf /usr/lib/llvm-21/bin/llvm-as "$METAL/bin/llvm-as"
  (cd "$TREE" && PATH="$METAL/bin:$PATH" PYTHONDONTWRITEBYTECODE=1 python3 scripts/build-adreno-metal-bridge.py --target ios "$@")
}

# 把 Cargo.lock 里的版本改成清单里的；第二次调用时还有差别就停下
pin_crates() {
  local lock=$BRIDGE/Cargo.lock name now want
  crates | python3 -c '
import sys, tomllib
key = lambda v: v.split(".")[:1] if v[0] != "0" else v.split(".")[:2]
lock = {(p["name"], p["version"]) for p in tomllib.load(open(sys.argv[1], "rb"))["package"]}
for line in sys.stdin:
    name, version, _ = line.split()
    if (name, version) not in lock:
        print(name, next((v for n, v in lock if n == name and key(v) == key(version)), "-"), version)' "$lock" > "$METAL/crates.differ"
  [ -s "$METAL/crates.differ" ] || return 0
  [ "${1:-}" != check ] || { echo "Rust 依赖与清单不符："; cat "$METAL/crates.differ"; exit 1; }
  while read -r name now want; do
    [ "$now" = - ] || "$METAL/bin/cargo" update -q --manifest-path "$BRIDGE/Cargo.toml" -p "$name@$now" --precise "$want" < /dev/null
  done < "$METAL/crates.differ"
  pin_crates check
}

download() {
  local where name bytes sha url m2v_url m2v_rev mesa_url mesa_rev mesa_tree jobs=() job extra
  mkdir -p "$DL"
  stage
  while IFS='|' read -r where name bytes sha url; do
    get "$name" "$bytes" "$sha" "$url" < /dev/null & jobs+=($!)
  done < <(files)
  { read -r m2v_url m2v_rev; read -r mesa_url mesa_rev mesa_tree; } < <(pins)
  source_at "$M2V" "$m2v_url" "$m2v_rev" < /dev/null & jobs+=($!)
  source_at "$MESA" "$mesa_url" "$mesa_rev" < /dev/null & jobs+=($!)
  for job in "${jobs[@]}"; do wait "$job" || { wait; echo "下载没有完成，重新运行会接着下载缺少的"; exit 1; }; done
  [ "$(git -C "$MESA" rev-parse 'HEAD^{tree}')" = "$mesa_tree" ] || { echo "Mesa 的内容与上游记录不符"; exit 1; }
  # Mesa 只在 MacBook 上展开；metal2vulkan 在这里也要用
  [ -f "$M2V/Cargo.toml" ] || git -C "$M2V" reset -q --hard
  rust
  bridge_script --manifest-only > /dev/null
  [ -f "$BRIDGE/Cargo.lock" ] || "$METAL/bin/cargo" generate-lockfile --manifest-path "$BRIDGE/Cargo.toml"
  pin_crates
  "$METAL/bin/cargo" fetch --locked --manifest-path "$BRIDGE/Cargo.toml" --target aarch64-apple-ios --target x86_64-unknown-linux-gnu
  extra=$(comm -13 <(crates | awk '{ print $1 "-" $2 ".crate" }' | sort) <(find "$CARGO_HOME/registry/cache" -name '*.crate' -printf '%f\n' | sort))
  [ -z "$extra" ] || printf '清单之外的 Rust 依赖：\n%s\n' "$extra"
  du -sh "$DL" "$M2V/.git" "$MESA/.git" "$CARGO_HOME"
}

bridge() {
  [ -f "$TREE/stamp" ] && [ -f "$BRIDGE/Cargo.lock" ] || { echo "先运行 download"; exit 1; }
  stage; rust
  export CARGO_NET_OFFLINE=true
  # sha2-asm 有一个汇编文件，用内核构建的同一套工具编译成 Mach-O
  export CC_aarch64_apple_ios=$(xcrun --find clang) AR_aarch64_apple_ios=$(xcrun --find ar)
  bridge_script --reuse-current
}

# 编译好的 Turnip 由哪些内容决定：Mesa 的版本和补丁、内核接口头文件、编译脚本
turnip_key() { (cd "$TREE" && cat "$HERE/on-mac.sh" scripts/build-turnip-darwin.py scripts/mesa_patch_identity.py scripts/data/adreno-compiler-inputs.json \
  $(find patches/mesa drivers/Adreno740 -type f | LC_ALL=C sort)) | sha256sum | cut -c1-64; }

input() {
  local send=$METAL/send names=() where name
  [ -f "$BRIDGE/ios/libadreno_metal_bridge.a.json" ] || { echo "先运行 bridge" >&2; exit 1; }
  frontend_patches
  rm -rf "${METAL:?}/send"; mkdir -p "$send/send/air"
  cp "$BRIDGE"/ios/libadreno_metal_bridge.a{,.json} "$send/send/"
  turnip_key > "$METAL/turnip.key"
  if cmp -s "$METAL/turnip.key" "$METAL/turnip/key"; then cp -r "$METAL/turnip" "$send/send/turnip"; fi
  # MacBook 上没有 llvm-as：送去已经汇编好的结果，按 .ll 的名字存放
  cp "$BRIDGE/runtime_examples.air" "$BRIDGE/scanout_convert.air" "$BRIDGE/ycbcr_convert.air" "$send/send/air/"
  cp "$BRIDGE/function_constant.air" "$send/send/air/kernel_function_constant_gate_fold.air"
  while IFS='|' read -r where name _; do [ "$where" != mac ] || names+=("dl/$name"); done < <(files)
  tar -cf - -C "$HERE" on-mac.sh -C "$send" send -C "$METAL" "${names[@]}" \
    -C "$TREE" scripts patches drivers kits .cache/gpu-reference/metal2vulkan/.git .cache/mesa-work/.git | gzip -1
}

output() {
  local new=$METAL/out.new
  rm -rf "${METAL:?}/out.new"; mkdir -p "$new"
  tar -xf - -C "$new"
  if [ -d "$new/turnip" ]; then
    cp "$METAL/turnip.key" "$new/turnip/key"
    rm -rf "${METAL:?}/turnip"; mv "$new/turnip" "$METAL/turnip"
  fi
  python3 "$HERE/trust.py" "$new/NativeAdrenoMetal.bundle" "$new/plugin.trustcache"
  rm -rf "${METAL:?}/out"; mv "$new" "$METAL/out"
  du -sh "$METAL/out/NativeAdrenoMetal.bundle"
}

case ${1:-} in
  list | download | bridge | input | output) "$1" ;;
  *) sed -n '2,8s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
