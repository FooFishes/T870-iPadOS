# T870 硬件与启动资料

以下全部来自他人资料。自己平板的实测值见 [`t870/hardware.md`](../t870/hardware.md)，两者不同时以实测为准。

## 硬件

| 项目 | 值 | 来源 |
|---|---|---|
| 型号 / 代号 | SM‑T870 / `gts7lwifi` | LineageOS |
| SoC | SM8250‑AB（骁龙 865+），Adreno 650 | LineageOS |
| 内存 / 存储 | 6 或 8 GB / 128、256、512 GB | LineageOS |
| 屏幕 | 11 英寸 LCD，1600×2560，面板 IC 为 NT36523 | LineageOS、T870 移植 |
| 触摸 | Novatek，QUP SE5 I2C | T870 移植 |
| Wi‑Fi / 蓝牙 | QCA6390 | T870 移植 |

## 与 S7+（SM‑T970）的主要差异

| 项目 | T870 | T970 |
|---|---|---|
| 面板 | NT36523 LCD | S6TUUM3 双 DSI |
| 触摸 | Novatek | STM fts1ba90a |

## 内存与 UEFI（T870 移植作者的配置）

| 项目 | 值 |
|---|---|
| DRAM bank | `0x80000000 + 0x3cc00000`，`0xc0000000 + 0x140000000` |
| framebuffer | `0x9c000000`，保留区长 `0x2300000` |
| UEFI FD | `0x9fc00000`，长 `0x300000` |

## 分区（T870 移植作者重新分区后的布局）

**不能照抄。** 分区号和 LBA 随存储容量和分区方式变化。

| 分区 | 用途 |
|---|---|
| `sda22` | boot，68 MiB |
| `sda35` | Android userdata（缩小后） |
| `sda36` | ESP，512 MiB，存放内核与 payload |
| `sda37` | 32 GiB，iPadOS 系统与数据 |
| `sda38` | 512 MiB，持久启动日志 |

## 按键（LineageOS）

- 下载模式：插着 USB，按住音量上 + 音量下 + 电源。
- Recovery：关机后按住音量上 + 电源。

## 来源

- [LineageOS wiki 数据](https://github.com/LineageOS/lineage_wiki/blob/main/_data/devices/gts7lwifi.yml)
- [T870 移植](https://github.com/randwardatake/unixnu-gts7lwifi)
- [S7+ 移植](https://github.com/rui12366B/UniXNU-gts7xlwifi)
