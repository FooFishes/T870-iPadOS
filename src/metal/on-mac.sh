#!/bin/bash
# 在 MacBook 的临时目录里编译 Turnip 和 Metal 插件。由 build-plugin.sh 送过去并启动，不要单独运行：
# 临时目录的建立和删除都由 build-plugin.sh 负责。WORK 是这个临时目录，本文件在 $WORK/tree。
# 标准输出是结果（tar），其余信息写到标准错误。系统自带的 bash 是 3.2。
set -euo pipefail
[ -n "${WORK:-}" ] && [ "$PWD" = "$WORK/tree" ] || { echo "由 build-plugin.sh 启动"; exit 2; }
exec 3>&1 1>&2
threads=$(sysctl -n hw.ncpu)
tools=$WORK/tools/bin venv=$PWD/.cache/mesa-venv
mkdir -p "$tools" .cache/mesa-tools/bin "$WORK/glslang"
step() { echo "[$(date +%H:%M:%S)] $*"; }
wrapper() { cat > "$1"; chmod +x "$1"; }

# 源码没有变时，send/turnip 里是以前编译好的 Turnip（prepare.sh 核对），不再编译
turnip=build/mesa-tu-ios/src/freedreno/vulkan/libvulkan_freedreno.dylib
reuse=
if [ -f send/turnip/libvulkan_freedreno.dylib ]; then
  reuse=1; mkdir -p "${turnip%/*}"
  cp send/turnip/libvulkan_freedreno.dylib "$turnip"
  cp send/turnip/builtin-build-profile.json build/mesa-tu-ios/
fi

step "工具"
# 系统的 bison 是 2.3，Mesa 要 3.7 以上
(
  [ -z "$reuse" ] || exit 0
  tar -xJf dl/bison-3.8.2.tar.xz -C "$WORK"
  cd "$WORK/bison-3.8.2"
  { ./configure --prefix="$WORK/tools" --disable-nls --disable-dependency-tracking && make -j"$threads" MAKEINFO=true && make install MAKEINFO=true; } > "$WORK/bison.log" 2>&1
) &
bison=$!
# 系统的 Python 是 3.9，Mesa 要 3.10 以上，上游脚本要 3.11 以上
tar -xzf dl/cpython-*.tar.gz -C "$WORK"
tar -xzf dl/glslang-*.tar.gz -C "$WORK/glslang"
"$WORK/python/bin/python3.13" -m venv "$venv"
"$venv/bin/python" -m pip install -q --no-index --no-cache-dir --no-compile --disable-pip-version-check --find-links dl \
  -r scripts/requirements-adreno-compiler.txt ninja==1.13.2
export PATH=$tools:$venv/bin:$PATH

for found in "$WORK"/glslang/bin/glslang{Validator,} "$WORK"/glslang/*/bin/glslang{Validator,}; do [ ! -x "$found" ] || break; done
[ -x "$found" ] || { echo "glslang 的包里没有找到程序"; exit 1; }
wrapper "$tools/glslangValidator" <<W
#!/bin/bash
exec "$found" "\$@"
W
# 上游用 glslc 编译几个自检着色器再用 spirv-val 检查。glslang 两样都能做，不另外下载
wrapper "$tools/glslc" <<W
#!/bin/bash
# glslc --target-env=vulkan1.1 -O 源文件 -o 输出
[ \$# = 5 ] && [ "\$1" = --target-env=vulkan1.1 ] && [ "\$2 \$4" = "-O -o" ] || { echo "没有预料到的参数：\$*" >&2; exit 2; }
exec "$found" -V --quiet --target-env vulkan1.1 --spirv-val -o "\$5" "\$3"
W
wrapper "$tools/spirv-val" <<W
#!/bin/bash
exit 0   # glslc 那一步已经带 --spirv-val
W
# llvm-as -o 输出 源文件：WSL 里已经汇编好，按名字取
wrapper "$tools/llvm-as" <<W
#!/bin/bash
[ \$# = 3 ] && [ "\$1" = -o ] || { echo "没有预料到的参数：\$*" >&2; exit 2; }
exec cp "$PWD/send/air/\$(basename "\$3" .ll).air" "\$2"
W
# 上游脚本先要求有 cargo，才去看有没有现成的桥接库。桥接库已经在 WSL 里编译好，真的运行到它就是出错了
wrapper "$tools/cargo" <<'W'
#!/bin/bash
echo "桥接库与源码不一致，不应当在 MacBook 上编译：$*" >&2; exit 1
W
# 上游固定 -j6，换成本机的线程数。这个目录在上游脚本的 PATH 里排第一
wrapper .cache/mesa-tools/bin/ninja <<W
#!/bin/bash
for word; do shift; [ "\$word" != -j6 ] || word=-j$threads; set -- "\$@" "\$word"; done
exec "$venv/bin/ninja" "\$@"
W

step "源码"
git -C .cache/gpu-reference/metal2vulkan reset -q --hard
git -C .cache/mesa-work reset -q --hard
python -c 'import json; print("\n".join(json.load(open("scripts/data/adreno-compiler-inputs.json"))["patches"]))' > "$WORK/patches"
while read -r patch; do git -C .cache/mesa-work apply "$PWD/$patch" < /dev/null; done < "$WORK/patches"
# Turnip 用 -undefined dynamic_lookup 链接。Xcode 27 的链接器这时改用旧的重定位格式，而上游最后一步
# （macho-self-bind-weak-imports.py）只认 chained fixups，所以在链接参数里明确要求它
python - <<'P'
from pathlib import Path
script = Path('scripts/build-turnip-darwin.py')
text = script.read_text()
old, new = '% (k, flags) for k in', "% (k, flags + ['-Wl,-fixup_chains'] * ('link' in k)) for k in"
if text.count(old) != 1:
    raise SystemExit('build-turnip-darwin.py 的写法变了，不能加链接参数')
script.write_text(text.replace(old, new))
P
wait "$bison" || { tail -20 "$WORK/bison.log"; exit 1; }

step "检查插件源码"
# 编译 Turnip 要几分钟，先用几秒确认插件的源码齐全、没有编译错误
python scripts/gen-turnip-smoke-shaders.py > /dev/null
syntax() {
  xcrun --sdk iphoneos clang++ -target arm64-apple-ios17.0 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations -DNATIVE_METAL_BUILD_ID='""' -std=c++17 \
    -I drivers/Adreno740 -I kits/AdrenoPM4 -I .cache/mesa-work/include -I build/turnip-smoke -ferror-limit=0 -fsyntax-only "$@"
}
checks=()
for source in NativeAdrenoMetalPlugin.mm NativeBridgeMetalFrontend.mm NativeOsLogExport.mm; do syntax -fobjc-arc "drivers/AdrenoMetal/$source" & checks+=($!); done
syntax drivers/AdrenoMetal/NativeAdrenoProbeDaemon.cpp & checks+=($!)
failed=
for check in "${checks[@]}"; do wait "$check" || failed=1; done
[ -z "$failed" ] || exit 1

if [ -n "$reuse" ]; then step "Turnip（使用以前编译好的）"; else
  step "Turnip"
  python scripts/build-turnip-darwin.py --target ios || { tail -40 .cache/mesa-tu-ios-build.log; exit 1; }
fi
step "插件"
# 桥接库由上游脚本核对来源和 SHA-256，一致才使用
NMB_PREBUILT_BRIDGE=$PWD/send/libadreno_metal_bridge.a.json \
  python scripts/build-adreno-metal-plugin.py --target ios --no-replay --reuse-bridge --pagesize 16384
step "传回"
extra=()
# 新编译的 Turnip 原样传回去保存，插件里的那份去掉了符号并改过
mkdir "$WORK/keep"
if [ -z "$reuse" ]; then mkdir "$WORK/keep/turnip"; cp "$turnip" build/mesa-tu-ios/builtin-build-profile.json "$WORK/keep/turnip/"; fi
[ -z "${SYMBOLS:-}" ] || [ ! -d build/adreno-metal-plugin/NativeAdrenoMetal.dSYM ] || extra=(NativeAdrenoMetal.dSYM)
tar -cf - -C build/adreno-metal-plugin NativeAdrenoMetal.bundle trust.json ${extra[@]+"${extra[@]}"} -C "$WORK/keep" . >&3
