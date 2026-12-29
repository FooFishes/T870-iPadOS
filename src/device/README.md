# 设备层

SM‑T870 的 UniXNU 设备仓库，自己编写。底层依赖是上游 UniXNU 及其公共组件，不包含、也不依赖其他作者的 T870 移植。

| 文件 | 内容 |
|---|---|
| `board.toml` | 组件选择、内核配置与补丁顺序、启动参数、内存窗口 |
| `dts/gts7lwifi.dts` | 板级设备树，数值来自[本机实测](../../t870/hardware.md) |
| `configs/gts7lwifi_defconfig` | 本机的内核选项 |
| `patches/xnu/` | 补丁清单 `series`；`upstream-deps.series` 补上上游漏列的一个依赖 |
| `package/Gts7lPlatform` | 电源管理节点、定时重启、核心间信号测试，以及下面的诊断功能 |
| `package/Gts7lUfs` | UFS 存储驱动；只有 `ipados-data` 分区可写，系统卷逐块校验 |
| `package/Gts7lDisplay` | 把引导程序点亮的帧缓冲交给上游组件 `GopFramebuffer`，iPadOS 的画面由 CPU 复制到屏幕 |
| `package/Gts7lTouch` | 触摸屏驱动：经 I2C 读取 NT36523 的触点，作为标准触摸屏交给系统；边缘手势的标记也在这里补上 |
| `package/Common` | 各驱动共用的寄存器访问函数 |
| `scripts/` | 编译上面各部分，并对照内核缓存核对苹果驱动的布局 |

## 诊断用的启动参数

写在 `src/uefi/build.sh` 的附加参数里，默认都不开。输出进内核日志；数据卷可写时，系统日志里也有一份。

| 参数 | 作用 |
|---|---|
| `autoreset=N` | N 秒后重启并回到 TWRP |
| `gts7l-trace=N` | 记录进程号不大于 N 的进程的系统调用 |
| `gts7l-stuck=名称,名称` | 报告这些程序里停住超过 10、30、90、270 秒的线程和调用栈，用 `src/system/stuck.py` 换成函数名 |
| `gts7l-top=N` | 每 N 秒报告占用 CPU 最多的进程 |
| `gts7l-cpufreq=N` | 1 记录 CPU 频率表和实测频率；2 另外切到最高频 |
| `gts7l-touch=N` | 1 启用触摸屏；2 不碰硬件，只向系统登记设备，供模拟器测试 |
| `gts7l-touch-demo=N` | 从第 N 秒起，每 10 秒自动上滑、左滑、点按一次；0 关闭 |

## 内存布局

Bootloader 上报的三段内存中，后两段首尾相接：`0xc0000000`–`0x280000000`，共 7 GiB。安全监控、TIMA、RKP、协处理器固件和 framebuffer 都在第一段（`0xbbb00000` 以下），所以 XNU 只用后两段，不需要在内核里处理第一段的大量保留区。

内核的窗口是 `0x110000000` 起的 5.5 GiB，必须是一整块连续内存。`0x100000000` 起、长 `0x0ad00000` 的 sec_debug 转储区不使用；窗口之上的 256 MiB 和 `0xc0000000` 起的 1 GiB 留给 UEFI。

最初只给 896 MiB。iPadOS 能启动，但空闲内存只剩约 6 MiB，系统文件的内存页反复被丢弃又读回，非常慢。
