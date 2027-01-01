# 本机硬件实测

除标明“参考”的内容外，均为 **2026-12-29 在自己的平板上只读实测**（adb + root）。序列号等唯一标识不记录。

## 设备

| 项目 | 实测值 |
|---|---|
| 型号 / 代号 | SM‑T870 / `gts7lwifi`，板级 revision 7 |
| SoC | SM8250（`soc_id` 356，rev 2.1），4×A55 1.80 GHz + 3×A77 2.42 GHz + 1×A77 3.09 GHz |
| GPU | Adreno 650v3 |
| 内存 | 8 GB |
| 存储 | 三星 `KLUEG8UHDB-C2D1`，256 GB UFS，逻辑扇区 4096 字节 |
| 屏幕 | `ss_dsi_panel_NT36523_PPA957DB1_WQXGA`，lcd_id `07F241`，1600×2560，视频模式（引导程序以 120 Hz 点亮），48/60/96/120 Hz |
| CPU 特性 | 无 PAC（`Features` 中没有 `paca`/`pacg`），因此使用 arm64 的 iPadOS 17 |

## 软件状态

| 项目 | 实测值 |
|---|---|
| Bootloader | `T870XXS8DXH1`，**已解锁**（内核命令行 `verifiedbootstate=orange`） |
| Knox | 已熔断（`warranty_bit=1`） |
| 系统 | 基于 Tab S9+（`X810XXS6EZI2`）的移植 ROM，MinsOS 1.2.3，Android 16 |
| vendor | `T870XXS8DXH1` |
| 内核 | 4.19.325‑Paradigm，4 KiB 页 |
| Root | KernelSU Next，adb shell 可用 `su` |
| Recovery | TWRP（`twrp_gts7lwifi-eng`，基于 Android 12，2026‑10‑10 构建），adb 直接是 root |
| boot 镜像 | header v2，page 4096，内核与 ramdisk 均在其中 |

`getprop` 会显示型号 SM‑X810、Bootloader 已锁定、Knox 未熔断。型号来自移植 ROM，后两项与内核命令行不符。**以 `/proc/cmdline` 为准。**

## I2C 外设

| 总线‑地址 | 芯片 | 用途 |
|---|---|---|
| 4‑0062 | NVT `nvt-ts`（NT36523） | 触摸 |
| 10‑0056 | Wacom `w90xx` | S Pen |
| 7‑0040 至 0043 | CS35L41 ×4 | 扬声器功放 |
| 2‑0066 | MAX77705 | 充电与电量计 |
| 2‑0057 | PCA9468 | 直充 |
| 5‑0029 | ISL98608 | 显示供电 |
| 6‑002a | `stm32_pogo` | 键盘触点 |
| 8‑0028 | PS5169 | USB‑C redriver |

总线号是 Linux 编号，不等于 QUP SE 编号。Wi‑Fi / 蓝牙为 QCA6390（由固件目录判断）。

## 蓝牙（QCA6390，来源：平板自己的设备树）

| 项目 | 数值 |
| --- | --- |
| 串口 | QUP SE6，寄存器 `0x998000`，中断 SPI 607（`0x25f`），4 线，带硬件流控 |
| 引脚 | GPIO 16 CTS，17 RTS，18 TX，19 RX，功能名 `qup6` |
| 蓝牙开关 | GPIO 76（`bt-reset`），拉低为关 |
| 供电指示 | GPIO 124（`bt-sw-ctrl`） |
| 供电 | 和 Wi‑Fi 共用：SMPA6、SMPA5、SMPC8、SMPA4。蓝牙节点里写的 Wi‑Fi 开关 GPIO 20 不对，本机是 GPIO 90 |
| 固件 | `htbtfw20.tlv`、`htnv20.bin` |

芯片回答的版本：产品 `0x10`，芯片 `0x400a0200`；装好固件后是 HCI 11（蓝牙 5.2）。

iPadOS 的 `bluetoothd` 经内核控制接口 `com.apple.uart.sk.bluetooth` 收发 H4 数据，速率和封装方式取自设备树节点 `bluetooth` 的 `transport-speed`、`transport-encoding`，地址取自同一节点的 `local-mac-address`。

## 内存

设备树 `/memory` 的三段：

| 起始 | 长度 | 结束 |
|---|---|---|
| `0x80000000` | `0x3bb00000` | `0xbbb00000` |
| `0xc0000000` | `0xc0000000` | `0x180000000` |
| `0x180000000` | `0x100000000` | `0x280000000` |

**与参考 T870 移植不同，不能直接用它的内存配置：**

| 项目 | 本机 | 参考 T870 移植 | 参考 S7+ 移植 |
|---|---|---|---|
| DRAM 顶端 | `0x280000000` | `0x200000000` | `0x280000000` |
| 第一段长度 | `0x3bb00000` | `0x3cc00000` | 未比较 |

主要保留区：

| 区域 | 起始 |
|---|---|
| hyp | `0x80000000` |
| cont_splash（framebuffer） | `0x9c000000` |
| ramoops | `0x9fa00000` |
| hdm | `0x9fb00000` |
| tima | `0xb0100000` |
| rkp | `0xb0200000` |

参考移植的 UEFI FD 位于 `0x9fc00000`，长 `0x300000`；是否适用于本机仍需验证。

## 分区（`sda`，4096 字节块）

| 分区 | 名称 | 起始块 | 块数 | 大小 |
|---|---|---|---|---|
| sda21 | dtbo | 102163 | 2560 | 10 MiB |
| sda22 | boot | 104723 | 17408 | 68 MiB |
| sda23 | recovery | 122131 | 21213 | 82 MiB |
| sda28 | super | 159744 | 2483200 | 9.5 GiB |
| sda31 | cache | 2983424 | 153600 | 600 MiB |
| sda35 | userdata | 3166720 | 30768640 | 117 GiB |
| sda36 | ipados-os | 33935360 | 1483776 | 5.7 GiB |
| sda37 | ipados-systemos | 35419136 | 806400 | 3.1 GiB |
| sda38 | ipados-hashes | 36225536 | 18432 | 72 MiB |
| sda39 | ipados-data | 36243968 | 26214400 | 100 GiB |

- 没有 A/B 槽位。
- `sda36` 至 `sda39` 是 2026-12-30 为 iPadOS 新增的，空间来自缩小 `userdata`（原来 226 GiB，占满磁盘）。
- `userdata` 为 F2FS，启用文件级加密，缩小前已用 43 GiB。

## 固件与参考移植的比较

| 固件 | 结果 |
|---|---|
| GPU：GMU、SQE、ZAP（6 个文件） | 全部一致 |
| Wi‑Fi：`m3.bin` | 一致 |
| Wi‑Fi：`amss20.bin`、`bdwlan.*`、`regdb.bin` | 不同，应使用本机文件 |
| ADSP | 未比较；参考值对应合成后的 `adsp.mbn`，本机尚未合成 |

## 按键（参考：LineageOS）

- 下载模式：插着 USB，按住音量上 + 音量下 + 电源。
- Recovery：关机后按住音量上 + 电源。

## 参考来源

- [LineageOS wiki 数据](https://github.com/LineageOS/lineage_wiki/blob/main/_data/devices/gts7lwifi.yml)
- [T870 移植](https://github.com/randwardatake/unixnu-gts7lwifi)
- [S7+ 移植](https://github.com/rui12366B/UniXNU-gts7xlwifi)
