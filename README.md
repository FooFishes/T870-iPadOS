# T870-iPadOS

把 iPadOS 17.7.11 移植到三星 Galaxy Tab S7 Wi‑Fi（SM‑T870，`gts7lwifi`，骁龙 865+ / SM8250），基于 [UniXNU](https://github.com/UniXNU/UniXNU)。

> **现在能用到什么程度**：平板从闪存启动到主屏幕，由 GPU 绘制，触摸、S Pen、Wi‑Fi、旋转和录音可用，并能和安卓双启动。**还不能充电，没有声音，数据没有加密**，不适合当主力设备。

## 状态

对应真机版本 v169。逐项说明见[功能对照表](FEATURES.md)。

| 程度 | 功能 |
|---|---|
| 可用 | 触摸、屏幕键盘、S Pen、GPU 加速、亮度与自动亮度、旋转、麦克风、电量显示、关机和重启、主要的自带应用和小组件 |
| 部分可用 | Wi‑Fi（不支持 WPA3 和企业认证）、蓝牙（只试过配对）、定位（只靠 Wi‑Fi）、Safari（视频没有试过）、相机（默认关闭，没有自动对焦） |
| 不能用 | 充电、扬声器和耳机、USB 数据、microSD、Apple ID 和 App Store、天气和股票的数据 |

## 文档

| 想了解 | 看这里 |
|---|---|
| 现在做到哪里，接下来做什么 | [PROGRESS.md](PROGRESS.md) |
| 某个功能能不能用 | [FEATURES.md](FEATURES.md) |
| 遇到的毛病有没有原因和办法 | [KNOWN_ISSUES.md](KNOWN_ISSUES.md)，修好的在 [docs/fixed-issues.md](docs/fixed-issues.md) |
| 每一步是怎么做出来的 | [docs/history.md](docs/history.md) |
| 平板的硬件、内存和分区 | [t870/hardware.md](t870/hardware.md) |
| 驱动和启动参数 | [src/device](src/device/README.md) |

## 怎样启动

```
选 iPadOS：三星引导器 → 系统选择菜单 → 自己的 UEFI → DarwinBoot → XNU 内核 → iPadOS
选安卓：    三星引导器 → 系统选择菜单 → 原来的安卓
```

- 菜单、UEFI、内核和驱动都在 `boot` 分区的一个镜像里，引导器和 `recovery`（TWRP）不改动。写回原来的 `boot`，安卓就恢复原样。
- iPadOS 在从 `userdata` 末尾分出的四个分区里。系统分区只读，每读一块都核对 SHA‑256；只有 `ipados-data` 可以写入。

| 选择 | 原因 |
|---|---|
| iPadOS 17.7.11（21H461） | 它用 arm64 程序。SM8250 没有硬件 PAC，运行不了 iPadOS 27 和 macOS 27 的 arm64e 程序 |
| iPad Pro 12.9 英寸第二代（iPad7,1）的 IPSW | UniXNU 的 `ipados-17.7.11-21H461` 配置使用它 |
| 设备层自己编写 | 依赖上游 UniXNU 和公共组件，硬件数值来自本机实测。其他作者的同系列移植只用来对照结果，不复制代码，见 [ref](ref/README.md) |

## 从源码到平板

在 Linux 或 WSL2 里编译，源码和输出放在 Linux 自己的文件系统里，不要放在 `/mnt/c/`。Metal 插件和空白数据卷要用 macOS 制作。下面只列顺序，参数和条件见各自的说明。

| 步骤 | 命令 | 说明 |
|---|---|---|
| 1. 准备文件 | – | IPSW 见[清单](third-party/MANIFEST.toml)，固件和分区备份取自自己的平板，见 [t870](t870/README.md) |
| 2. 编译内核和驱动 | `src/kernel/build.sh` | [src/kernel](src/kernel/README.md) |
| 3. 编译 Metal 插件 | `src/metal/build-plugin.sh` | [src/metal](src/metal/README.md) |
| 4. 制作系统盘和数据卷 | `src/system/make-disk.py`、`make-data.sh` | 用法在文件开头 |
| 5. 缩小 `userdata`，建立分区，写入系统 | `src/partition/plan.py`、`on-pad.sh`、`write-system.sh` | 用法在文件开头；先用 `rehearse.sh` 在电脑上演练 |
| 6. 打包启动镜像 | `src/uefi/build.sh daily` | [src/uefi](src/uefi/README.md)，先用 `qemu` 在模拟器里测试 |
| 7. 与安卓合成双系统镜像 | `src/dualboot/build.py`、`verify.py` | [src/dualboot](src/dualboot/README.md) |

## 目录

| 路径 | 内容 |
|---|---|
| [`src/`](src/README.md) | 全部代码 |
| [`docs/`](docs/) | 开发记录和已修复的问题 |
| [`t870/`](t870/README.md) | 自己平板的实测数据；备份、固件和日志只留在本机 |
| [`ref/`](ref/README.md) | 参考仓库的固定版本和他人的硬件资料 |
| [`third-party/`](third-party/README.md) | IPSW、原厂固件包的清单；文件只留在本机 |

## 动手之前

1. 解锁引导器会清空数据，并永久触发 Knox 熔断。
2. 先备份 GPT、boot、recovery、EFS 和 persist，另存一份到别的磁盘，并确认能用按键进入 TWRP 和下载模式。
3. 别人仓库里的分区号和 LBA 不能直接用，以自己平板的 GPT 为准。
4. 每次写入分区后回读，比对 SHA‑256。

## 版权

仓库里没有 Apple、Qualcomm 或 Samsung 的二进制文件，要自己从官方 IPSW 和自己的平板取得。编译出的镜像含有这些文件；带 Wi‑Fi 的内核还把 GPL 代码和苹果的内核组件链接在一起。**镜像只能自己使用，不能分发。**

这是个人研究项目，与上述公司无关。
