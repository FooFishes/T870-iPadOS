# T870-iPadOS

在三星 Galaxy Tab S7 Wi‑Fi（SM‑T870，`gts7lwifi`，骁龙 865+ / SM8250）上移植 iPadOS 17.7.11，基于 [UniXNU](https://github.com/UniXNU/UniXNU)。

> **当前状态：准备阶段。** 已完成平板的只读探查；还没有编译过，也没有写入过平板。进度见 [PROGRESS.md](PROGRESS.md)。

## 目标

| 项目 | 选择 | 原因 |
|---|---|---|
| 系统 | iPadOS 17.7.11（21H461） | 属于 arm64；SM8250 没有硬件 PAC，不满足 iPadOS 27 / macOS 27 的 arm64e 要求 |
| 系统来源 | iPad Pro 12.9 英寸第二代（iPad7,1）的 IPSW | UniXNU 的 `ipados-17.7.11-21H461` 配置使用它 |
| 起点 | `randwardatake/unixnu-gts7lwifi` | 同型号，作者记录已启动到 launchd，未进入桌面 |
| 驱动参考 | `rui12366B/UniXNU-gts7xlwifi` | 同 SoC 的 S7+（SM‑T970），作者记录桌面、触摸、Wi‑Fi、声音可用 |

## 目录

| 路径 | 内容 |
|---|---|
| [`ref/`](ref/README.md) | 他人的参考资料：参考仓库的固定版本、硬件笔记 |
| [`third-party/`](third-party/README.md) | IPSW、原厂固件包等第三方文件。文件只留在本机，仓库里只有[清单](third-party/MANIFEST.toml) |
| [`t870/`](t870/README.md) | 自己平板的实测数据、备份、固件和移植过程 |
| [`src/`](src/README.md) | 开发过程中的代码 |
| [`PROGRESS.md`](PROGRESS.md) | 开发计划与完成情况 |

## 构建环境

使用 Linux 或 WSL2。UniXNU 不支持在 Windows 上直接构建；用 WSL2 时，源码要放在 WSL 自己的文件系统里（如 `~/unixnu/`），不要放在 `/mnt/c/`。

## 安全规则

1. 写入平板之前，先备份 GPT、boot、recovery、EFS、persist 等分区，并实际演练一次恢复。
2. 别人仓库里的分区号和 LBA 不能直接用，必须以自己平板的 GPT 为准。
3. 每次写入分区后回读并比对 SHA‑256。
4. 解锁 Bootloader 会清空数据，并永久触发 Knox 熔断。

## 版权

本仓库不包含 Apple、Qualcomm 或 Samsung 的二进制文件，需自行从官方 IPSW 和自己的平板获取。这是个人研究项目，与上述公司无关。
