# T870-iPadOS

在三星 Galaxy Tab S7 Wi‑Fi（SM‑T870，`gts7lwifi`，骁龙 865+ / SM8250）上移植 iPadOS 17.7.11，基于 [UniXNU](https://github.com/UniXNU/UniXNU)。

> **当前状态：iPadOS 17.7.11 已能在平板上从闪存启动，用触摸解锁进入主屏幕并打开应用。** 画面还由 CPU 绘制，应用加载很慢，正在做 GPU 支持。各项功能见[功能对照表](FEATURES.md)，毛病见[已知问题](KNOWN_ISSUES.md)，进度见 [PROGRESS.md](PROGRESS.md)。

## 目标

| 项目 | 选择 | 原因 |
|---|---|---|
| 系统 | iPadOS 17.7.11（21H461） | 属于 arm64；SM8250 没有硬件 PAC，不满足 iPadOS 27 / macOS 27 的 arm64e 要求 |
| 系统来源 | iPad Pro 12.9 英寸第二代（iPad7,1）的 IPSW | UniXNU 的 `ipados-17.7.11-21H461` 配置使用它 |
| 设备层 | 自己编写，见 [`src/device`](src/device/README.md) | 以上游 UniXNU 和公共组件为依赖，硬件数值来自本机实测 |
| 参考 | `randwardatake/unixnu-gts7lwifi`（同型号）、`rui12366B/UniXNU-gts7xlwifi`（S7+） | 只用于了解已知问题和对照结果，不复制代码 |

## 目录

| 路径 | 内容 |
|---|---|
| [`ref/`](ref/README.md) | 他人的参考资料：参考仓库的固定版本、硬件笔记 |
| [`third-party/`](third-party/README.md) | IPSW、原厂固件包等第三方文件。文件只留在本机，仓库里只有[清单](third-party/MANIFEST.toml) |
| [`t870/`](t870/README.md) | 自己平板的实测数据、备份、固件和移植过程 |
| [`src/`](src/README.md) | 开发过程中的代码 |
| [`PROGRESS.md`](PROGRESS.md) | 开发计划与完成情况 |
| [`FEATURES.md`](FEATURES.md) | 功能对照表：硬件、当前状态 |
| [`KNOWN_ISSUES.md`](KNOWN_ISSUES.md) | 已知问题和修复方向 |

## 构建环境

使用 Linux 或 WSL2。UniXNU 不支持在 Windows 上直接构建；用 WSL2 时，上游源码和构建输出要放在 WSL 自己的文件系统里，不要放在 `/mnt/c/`。编译方法见 [`src/kernel`](src/kernel/README.md)。

## 安全规则

1. 写入平板之前，先备份 GPT、boot、recovery、EFS、persist 等分区，并实际演练一次恢复。
2. 别人仓库里的分区号和 LBA 不能直接用，必须以自己平板的 GPT 为准。
3. 每次写入分区后回读并比对 SHA‑256。
4. 解锁 Bootloader 会清空数据，并永久触发 Knox 熔断。

## 版权

本仓库不包含 Apple、Qualcomm 或 Samsung 的二进制文件，需自行从官方 IPSW 和自己的平板获取。这是个人研究项目，与上述公司无关。
