# 安卓和 iPadOS 双系统

一个 `boot` 镜像里放两个系统。开机后先出现一个短菜单，几秒后启动默认的那个；TWRP 始终在 `recovery` 分区，不受影响。

```
iPadOS
Android            ← 高亮的是默认项
Recovery (TWRP)

Android starts in  5 s
```

- 音量键移动，电源键确认。动过音量键后不再倒计时，一分钟没有操作才启动默认项。
- 开机时按住**音量下**：停在菜单，不倒计时。引导器自己不使用这个键。
- 菜单里的 Recovery 会重启到 TWRP。欧版引导器的“电源 + 音量上”要插着 USB 数据线才有效，所以留了这一项。
- 选择程序自己出错、iPadOS 部分不能启动时，都回到安卓。设备树最后才改，要回到安卓时先改回来。

2026-12-30 在真机上测试过（`--default android --timeout 5 --remember 0`）：菜单、音量键和电源键、倒计时后进安卓、选 Recovery 进 TWRP、
选 iPadOS 进桌面都正常；安卓运行过之后 `recovery` 分区没有变化。

## 为什么用这个办法

| 办法 | 结果 |
| --- | --- |
| **合成一个 `boot` 镜像（采用）** | 不需要读闪存就能启动两个系统；引导器给安卓的设备树、ramdisk、命令行都是原来的；不动分区和 TWRP。每次更新 iPadOS 内核要重写 `boot` |
| UEFI 菜单从别的分区读安卓镜像 | UEFI 里要有 UFS 驱动，安卓镜像要另找 40 MB 的地方，设备树和命令行要自己模仿引导器的做法。出错的机会多得多 |
| iPadOS 放进 `recovery` | 失去 TWRP，也就失去不用电脑的恢复手段 |

用内存里的标记传递选择也不可靠：iPadOS 重启是冷复位，内存内容多半丢失。

## 镜像的结构

```
boot 镜像（头部只改内核长度）
├─ 内核，gzip 压缩
│   ├─ 安卓内核，只有第一条指令换成“跳到选择程序”
│   ├─ 选择程序                 ┐ 都在安卓内核的 .bss 范围里，
│   ├─ BootShim 和 UEFI         │ 安卓启动时自己会清零
│   └─ iPadOS 的 payload        ┘
├─ 安卓的 ramdisk、设备树：不变
└─ 末尾的签名数据：不变，位置也不变
```

三星引导器每次把内核放在不同的地方（0xA0080000 加 0 到 63 个 32 KiB），并把这个偏移告诉安全固件。所以选择程序不移动安卓内核，
只在选中安卓时把第一条指令写回去，再带着原来的寄存器跳过去。

选中 iPadOS 时，payload 复制到 0xA8000000，设备树里 ramdisk 的位置改成它，然后运行 BootShim。之后和单独的 iPadOS 镜像完全一样。

大小：平时使用的 iPadOS 镜像合成后占 38 MB，上限 58 MB（后面是签名数据）。带上传感器和音频处理器的固件约 53 MB。
合成的内核超过安卓声明的大小时，`build.py` 会改大内核头部的数值，选择程序在启动安卓前改回来。

## 使用

都在 WSL 里运行。镜像含有三星和苹果的程序，不得提交或公开。

```bash
# 先用 src/uefi/build.sh daily 生成 iPadOS 的 boot.img。不要用带 autoreset 或 gts7l-script 的测试镜像：选了 iPadOS 就会自动重启或自动点按
python3 src/dualboot/build.py  t870/backup/partitions/boot.img boot.img dual.img --default android --timeout 5
python3 src/dualboot/verify.py dual.img t870/backup/partitions/boot.img boot.img     # 有任何一项“不符”就不要刷写
# 要按日志里的地址查源码时，build.py 加 --elf stage.elf 另存带符号的选择程序；verify.py 加 --elf stage.elf 核对它是不是这个镜像的
```

`build.py` 换文件的途中断电，镜像旁边也不会是另一次构建的 ELF。这要靠同步目录：直接在 Windows 上运行，或者输出所在的文件系统不能同步目录时，
断电后留下哪几步没有保证，要用 `verify.py --elf` 核对，或者重新构建。WSL 的磁盘和 `/mnt/c` 都能同步目录。

`--remember` 决定是否记住上次的选择，逐级打开：

| 值 | 作用 |
| --- | --- |
| 0 | 默认。不访问闪存，默认项写死在镜像里 |
| 1 | 读取 `ipados-hashes` 最后一块里的记录，作为默认项。只读 |
| 2 | 另外在按键选了另一个系统、并且它已经准备好启动之后，改写这条记录 |

记录要先在 TWRP 里用 `record.sh android` 或 `record.sh ipados` 建立一次；没有记录时选择程序不会写任何东西。
读写时存储控制器没有答复的话，选择程序会停掉它，并读回确认：版本号仍然读得到，使能位和请求位都是 0，隔 10 毫秒再看一次也一样。安卓会重新初始化控制器，不受影响；iPadOS 依靠引导器留下的状态，所以这次菜单里没有 iPadOS，重启后恢复。
如果控制器没有确认停下，它可能还会写内存，所以哪个系统都不会自动启动：

1. 菜单里只有 Recovery，倒计时结束就重启。“下次进 recovery”的标记写不成也照样重启，那样会回到菜单，控制器已经复位。
2. 重启没有生效时每隔约 7 秒再试一次，一直试下去。也可以按住电源键和音量下强制重启。
3. 这时才列出安卓，要按键选它。启动前再停用一次控制器；还不停就用时钟控制器（GCC）里的复位位复位它，和 Linux 的 `ufs-qcom.c` 做法相同。
   仍然没有确认停下就不启动安卓，显示 `Still busy: Android blocked`，回到第 2 步。

重新写入 iPadOS 系统（`src/partition` 的写入脚本）不会碰到这一块，重新分区后要再建立一次。

从安卓切换到 iPadOS：重启，在菜单里选；或先运行 `record.sh ipados`（要 root）再重启。
从 iPadOS 切换到安卓：重启，在菜单里选（日常镜像带 `gts7l-restart-menu=1`，用户重启时不再进 TWRP）。
用按键强制重启则先出现菜单，不直接进 TWRP：固件开机时写的“下次进 recovery”标记在按键复位后不起作用
（真机上见过一次，随后菜单的日志是 `status 1 spare 0`）。所以 iPadOS 卡死时，按键重启后要自己在菜单里选 Recovery。

## 测试

```bash
bash src/dualboot/tests/run.sh [设备树文件]                      # 菜单、主流程、读写记录、重启标记、record.sh、build.py，硬件是模拟的
python3 src/dualboot/build.py ... dual-qemu.img --qemu              # iPadOS 镜像也要是 QEMU 测试版
python3 src/uefi/qemu/run.py dual-qemu.img out --slot 37 ...        # iPadOS 分支，镜像的默认项要是 ipados
python3 src/dualboot/qemu/run.py dual-qemu.img <安卓备份> out keys  # 安卓分支，场景见脚本开头
```

QEMU 没有模拟缓存、三星的 hypervisor、真正的电源芯片和 GCC，这几样只能在真机上确认。复位 UFS 控制器的代码不编译进 QEMU 测试版。

## 日志

选择程序的日志在内核 ramoops 的转储区，启动 TWRP 或安卓后读 `/sys/fs/pstore/dmesg-ramoops-0`，每行以 `dualboot` 开头。
代价是安卓崩溃时留在那里的转储，会在下次经过菜单时被盖掉；控制台日志 `console-ramoops-0` 不受影响。

## 启动失败时怎样恢复

`boot` 是唯一改动的分区，写回备份就完全复原。备份：`t870/backup/partitions/boot.img`，
SHA-256 `567452725cd9514e610dfab85d64bd7a7f1a2d965a6f0c8dab24102975faeab4`。先核对再写。

1. **菜单能出现**：选 Recovery，进 TWRP。
2. **菜单不出现，或者画面停住**：按住电源键和音量下约 10 秒强制重启。插着 USB 数据线，屏幕一黑就改按电源键和音量上，进 TWRP。
3. 在 TWRP 里写回并读回核对：
   ```
   adb push boot.img /tmp/boot.img
   adb shell sha256sum /tmp/boot.img
   adb shell dd if=/tmp/boot.img of=/dev/block/by-name/boot bs=1M conv=fsync
   adb shell sha256sum /dev/block/by-name/boot
   ```
   不带电脑也可以：备份先放在 TWRP 能看到的存储里，用 TWRP 的“安装 → 安装镜像 → Boot”。
4. **TWRP 也进不去**：插着 USB 数据线，按住音量上、音量下和电源键，进下载模式。用 Odin 的 AP 栏写入只含 `boot.img` 的 tar。
   下载模式在引导器里，不受 `boot` 内容影响。
5. 写回后仍不能进安卓，问题不在 `boot`，不要继续刷别的分区，先取 TWRP 里的 `/sys/fs/pstore` 日志。
