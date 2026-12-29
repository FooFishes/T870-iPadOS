# 开发计划与完成情况

更新日期：2026-12-29

状态：`[x]` 完成，`[ ]` 未完成。只有在本项目中实际做过并看到结果的才算完成；其他作者的结果不算。

## 0. 准备

- [x] 调研 UniXNU 及 SM8250 相关移植
- [x] 确定首个目标为 iPadOS 17.7.11（21H461）
- [x] 建立仓库结构和第三方文件清单
- [x] 确认设备：SM‑T870，8 GB / 256 GB，已解锁，已 root

## 1. 设备体检与备份

- [x] 只读探查并记录 GPT、内存布局、屏幕与触摸型号、固件版本（见 [t870/hardware.md](t870/hardware.md)）
- [x] 保存主 GPT 到本机
- [x] 从镜像识别 Recovery：TWRP
- [x] 进入 TWRP，确认 root adb 可用
- [x] 备份两份 GPT、boot、recovery、EFS、persist 及 bootloader 所在 LUN，并与平板比对 SHA‑256
- [x] 把上述备份复制到 D 盘并校验
- [x] 备份 super、prism，并复制到 D 盘
- [x] 准备对应版本的原厂固件
- [ ] 演练一次恢复

## 2. 构建环境与输入

- [x] 在 WSL2 中安装 UniXNU 的 Linux 工具链
- [x] 下载 IPSW 并校验 SHA‑256
- [x] 从本机平板提取 GPU、Wi‑Fi、蓝牙、ADSP、SLPI 固件并比对
- [x] 导出本机平板运行中的设备树

## 3. 复现已有 T870 构建

- [ ] 构建 UEFI（Mu‑Silicium，`gts7lwifi`）
- [ ] 构建 iPadOS 17.7.11 内核与 payload
- [ ] 按本机 GPT 规划分区
- [ ] 真机：UEFI 菜单
- [ ] 真机：DarwinBoot 交接到内核
- [ ] 真机：launchd

## 4. 进入桌面

- [ ] 解决守护进程循环崩溃（参考移植记录的问题在 `containermanagerd`、`mobileactivationd`）
- [ ] 显示首帧
- [ ] 主屏幕

## 5. 外设

- [ ] 触摸（Novatek）
- [ ] 背光（NT36523 LCD）
- [ ] GPU 加速（Adreno 650）
- [ ] Wi‑Fi / 蓝牙（QCA6390）
- [ ] 声音、电池、USB、S Pen

## 待解决问题

| 问题 | 影响 |
|---|---|
| 没找到 S7 系列用 `fastboot boot` 免写盘启动的成功记录 | 每次测试可能都要写分区，必须先有可靠的恢复手段 |
| 参考移植的作者于 2026-12-18 恢复了原 boot 镜像 | 剩余的启动问题没有现成答案 |
| boot 分区只有 68 MiB，放不下完整镜像 | 需要单独的 ESP 分区存放内核和 payload |
| 本机 DRAM 顶端为 `0x280000000`，参考 T870 移植为 `0x200000000` | 内存配置要按本机修改，并对照 S7+ 移植 |
| `userdata` 占满剩余空间 | 数据可以清空（2026-12-29 确认），计划重建 `userdata`；动手前先完成备份和恢复演练 |

## 记录

- **2026-12-29**：完成调研，确定目标，建立仓库。
- **2026-12-29**：连接平板，完成只读探查；没有写入平板。
- **2026-12-29**：确认 `userdata` 可以清空；自己平板的资料移到 `t870/`，与参考资料分开；备份关键分区并提取固件。仍没有写入平板。
- **2026-12-29**：关键分区备份已在 D 盘另存一份；新增项目总览页面。
- **2026-12-29**：`super`、`prism` 备份完成，与平板一致，并已复制到 D 盘校验。除 `userdata`、`cache` 外的分区都有备份。
- **2026-12-29**：TWRP 3.7.1 可正常进入，adb 直接是 root；有 `sgdisk`、`make_f2fs`、`mke2fs`、`simg2img`，没有 `parted`、`screencap`；GPT 校验无问题；重启后能读到上次的 ramoops 日志。在 TWRP 里执行 `adb reboot` 后又回到了 TWRP（原因未查明），改用 `twrp reboot system` 后离开。
- **2026-12-29**：新增本机实时日志页，平板相关命令和输出留存在 `t870/logs/`。
- **2026-12-29**：iPadOS 17.7.11 IPSW 已下载并校验；UniXNU 工具链已装到 WSL 的 `/opt/unixnu-linux`，带 XNU 补丁的 Clang、ld64、mig、iig 验证可用。源码在 WSL 的 `~/unixnu/UniXNU`。
- **2026-12-29**：港版原厂固件 `T870XXS8DXH1` 已下载并校验；Odin 3.14.4 已比对四个来源，代码一致但都没有签名。开始首次构建内核：参考移植 `d7859eb`，UniXNU `4144043a`（参考作者的三个主机补丁只能套用在这一版附近，当前主线不行），配置 `gts7lwifi_bootstrap_defconfig`。
