# Metal 插件

iPadOS 的 Metal 通过这个插件使用平板的 GPU。插件由上游的三部分组成：UniXNU 的 AdrenoMetal（Metal 接口）、metal2vulkan（把 Metal 翻译成 Vulkan）和 Mesa 的 Turnip（Adreno 的 Vulkan 驱动）。这里只有编译和安装的脚本。

```sh
bash src/metal/build-plugin.sh --list     # 看下载清单
bash src/metal/build-plugin.sh download   # 下载到 WSL
bash src/metal/build-plugin.sh bridge     # WSL：编译 Rust 桥接库
bash src/metal/build-plugin.sh plugin     # MacBook：编译 Turnip 和插件
```

结果在 WSL 的 `~/unixnu/metal/out`，不进仓库。之后：

1. `src/uefi/build.sh` 打包时发现插件，会用 `trust.py` 生成信任列表并加入 boot 镜像。
2. `src/system/make-data.sh` 重新制作数据卷，把插件放到 `/private/var/ngpu/addons`。内核启动时把这个目录叠加到 `/System/Library/Extensions`。

插件和 boot 镜像要一起更新：信任列表按程序内容登记，换了插件而没有换 boot 镜像时，系统会拒绝加载。

## MacBook 上的过程

iPhoneOS SDK 只能在 MacBook 上使用。脚本在那里只建一个临时目录，工具（Python、bison、glslang、meson、ninja）都随输入送过去，主目录和缓存也指到这个目录里。结束或中断时删除，没有删掉就报错；`xcrun` 自己的小缓存不处理，其他新出现的文件会列出来。连接中断后可用 `build-plugin.sh check` 查看。
