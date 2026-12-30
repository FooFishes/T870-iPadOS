# 自己的 UEFI

本目录是 SM-T870 的 UEFI 平台，基于上游 Mu-Silicium 编写。它由三星引导器当作 Android 内核启动，负责把 XNU 内核载入内存并交出控制权。

第一版只使用开源模块，不带三星和高通的驱动：

- 屏幕沿用引导器已经点亮的画面。
- 内核、设备树和菜单配置打包在 boot 镜像的 ramdisk 里，因此只需要写 `boot` 一个分区。
- 没有按键、USB 和存储，所以菜单不等待，直接启动内核（`board.toml` 的 `[payload] timeout`）。

## 文件

| 路径 | 内容 |
| --- | --- |
| `Platforms/Samsung/gts7lwifiPkg/` | 平台包：模块清单、内存表、入口、日志 |
| `Resources/Configs/gts7lwifi.toml` | 固件地址和 boot 镜像格式 |
| `patches/` | 对 Mu-Silicium 的修正 |
| `build.sh` | 准备源码、编译、打包、模拟器测试 |
| `qemu/` | 模拟器测试：模仿引导器的交接，收集日志和画面 |
| `kernel-args.py` | 合并和检查内核启动参数：同名的以后面的为准，重复、不能用或太长时停下 |
| `manifest.py` | 查看内核里真正带有哪些固件和插件，按启动参数核对；比较两份镜像是不是出自同一次构建（内核相同，固件的源码相同），清单不完整时拒绝比较 |
| `tests/run.sh` | 打包工具的测试，在 WSL 里运行，不编译 |
| `select-dtb.py` | 从自己的 boot 备份里选出对应芯片版本的设备树 |
| `extract-dxe.py` | 从官方固件里提取原厂 UEFI 驱动，供研究；提取结果不提交 |

## 编译

先用 `src/kernel/build.sh` 编译内核，再在 WSL 里运行：

```sh
python3 src/uefi/select-dtb.py t870/backup/partitions/boot.img t870/firmware/boot/base.dtb
src/uefi/build.sh setup
src/uefi/build.sh qemu    # 模拟器测试
src/uefi/build.sh boot    # 真机用的镜像
src/uefi/build.sh daily   # 平时使用的镜像：打开所有验证过的功能，不自动重启
```

`daily` 打包之前按启动参数核对内核：打开的功能需要的固件和插件要真的在内核里，内核要是用现在的 `src/device` 编译的，缺一样就停下。`boot` 只提醒。
- 必须有 Metal 插件，确实不要时写 `PLUGIN=none`。
- 没有无线驱动或固件时，用 `WIRELESS=none src/kernel/build.sh build` 编译内核，再用 `WIRELESS=none src/uefi/build.sh daily` 打包。这样的镜像不打开 Wi-Fi 和蓝牙，只用于测试其余部分。
- 协处理器的固件不会自动放进内核，编译内核时要写 `GTS7L_DSP_FIRMWARE=slpi,adsp,files`。

镜像旁边的 `.manifest` 记录源码和补丁的版本、内核参数、内核里的每份固件和每个入包文件的 SHA-256。最后一行 `构建` 是它们合成的摘要，不含启动参数。UEFI 每次打包都重新编译，里面有调试信息编号和日期，两次的摘要不同，所以比较的是它的源码。双系统镜像里的 UEFI 和 `boot.img` 是否逐字节相同，由 `src/dualboot/verify.py` 检查。保存镜像时把 `.manifest` 一起保存，以后可以证明两份镜像（例如测试用的和日用的）出自同一次构建：

```sh
python3 src/uefi/manifest.py same daily.img test.img   # 列出不同的启动参数；内核、固件、插件有不同时返回非 0
```

## 日志

真机没有串口线，所以固件和内核都把日志写到内存里的 ramoops 区（`0x9FA40000`）。这段内存在普通重启后保留，Android 和 TWRP 会导出为 `/sys/fs/pstore/console-ramoops-0`。同样的内容也显示在屏幕上。

- 固件部分：`Library/CrashLogSerialPortLib`
- 内核部分：`../device/patches/xnu/ramoops-console.patch`，由启动参数 `ramoops=0x9fa40000` 打开

## 模拟器测试的范围

内存地址、设备树和 ramdisk 的位置与真机相同，所以可以验证入口、内存表、驱动加载、菜单和内核交接。

以下内容只能在真机上验证：引导器本身、屏幕、看门狗、SMMU、中断控制器地址和其余 7 个核心的启动。模拟器的中断控制器地址和 CPU 编号与真机不同，测试版只替换这两处。
