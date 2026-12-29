# 设备层

SM‑T870 的 UniXNU 设备仓库，自己编写。底层依赖是上游 UniXNU 及其公共组件，不包含、也不依赖其他作者的 T870 移植。

| 文件 | 内容 |
|---|---|
| `board.toml` | 组件选择、内核配置与补丁顺序、启动参数、内存窗口 |
| `dts/gts7lwifi.dts` | 板级设备树，数值来自[本机实测](../../t870/hardware.md) |
| `configs/gts7lwifi_defconfig` | 本机的内核选项 |
| `patches/xnu/` | 补丁清单；`ramoops-console.patch` 把内核日志写到屏幕和重启后可读的内存区；`upstream-deps.series` 补上上游漏列的一个依赖 |
| `scripts/build-absent-symbols.py` | 告诉静态链接器哪些可选接口本机没有 |

## 当前阶段

目标是内核启动并输出日志，只启用五个上游组件：`ArmDTPlatform`、`ArmCpu`、`SoftwareAES`、`XnuPrelink`、`DarwinBoot`。存储、显示、触摸、GPU 等在各自阶段加入。

已编译通过，尚未在平板上运行。

## 内存布局

Bootloader 上报的三段内存中，后两段首尾相接：`0xc0000000`–`0x280000000`，共 7 GiB。安全监控、TIMA、RKP、协处理器固件和 framebuffer 都在第一段（`0xbbb00000` 以下），所以 XNU 只用后两段，不需要在内核里处理第一段的大量保留区。

第一阶段的内存窗口是 `0xc0000000` 起的 1 GiB，其中没有任何保留区。扩大到 7 GiB 时，要排除 `0x100000000` 起、长 `0x0ad00000` 的 sec_debug 转储区。
