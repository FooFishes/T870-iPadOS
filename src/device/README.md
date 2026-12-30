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
| `package/Gts7lDisplay` | 把引导程序点亮的帧缓冲交给上游组件 `GopFramebuffer`，iPadOS 的画面由 CPU 复制到屏幕。背光也在这里：经 DSI 控制器给面板发亮度命令，并向系统提供亮度服务 |
| `package/Gts7lTouch` | 触摸屏驱动：经 I2C 读取 NT36523 的触点，作为标准触摸屏交给系统；边缘手势的标记也在这里补上 |
| `package/Gts7lPower` | 时钟、电量、温度和侧面按键：经 SPMI 读电源芯片，经 I2C 读 MAX77705 |
| `package/Gts7lPcie` | 0 号 PCIe 控制器，另一端是 Wi‑Fi 芯片 QCA6390：经 RPMh 供电，打开时钟和 PHY，建立链路。`PcieDevice.h` 是给网卡驱动用的接口 |
| `package/Gts7lWifi` | Wi‑Fi 驱动里属于本机的部分：给网卡划定 96 MiB 内存窗口、接收中断、启动 Linux 的 ath11k；`WifiStation.c` 和 `WifiKeys.c` 负责选择网络和 WPA2 握手；`WifiInterface.cpp` 和 `NetworkStack.cpp` 向 iPadOS 提供网卡 `en0`，`WifiSystem.c` 回答系统的查询、扫描和连接请求。正在开发，默认关闭 |
| `package/Gts7lBluetooth` | 蓝牙驱动：经串口启动 QCA6390、装入固件和设置，再用内核控制接口 `com.apple.uart.sk.bluetooth` 交给 iPadOS 的 `bluetoothd`。博通专用的命令由驱动回答“不支持”。协议部分是纯 C，在 `tests/` 里有电脑上的测试 |
| `package/Gts7lDsp` | 启动传感器处理器（SLPI）和音频处理器（ADSP），经公共内存和它们通信，给前者提供配置文件，读出加速度、陀螺仪、磁场和光线。`RemoteProcessor.h` 是给其他驱动用的接口。协议部分是纯 C，在 `tests/` 里有电脑上的测试。加速度计、陀螺仪和磁力计已在平板上读到，光线传感器还没有回应。默认关闭 |
| `package/Gts7lPen` | S Pen 和保护壳：经 I2C 读 WACOM W9021，作为内置的手写笔交给系统，应用看到的和 Apple Pencil 相同；霍尔传感器作为 Smart Cover 交给系统。数据包和坐标的计算是纯 C，用 `tests/run.sh` 检查 |
| `package/Gts7lMotion` | 把方向、运动和光线读数作为系统的事件服务交给 iPadOS；苹果的设备由协处理器判断方向，这里在内核里判断。`MotionSample.h` 是给传感器驱动用的接口 |
| `package/Gts7lGpu` | Adreno 650 驱动：供电、GMU、GPU 的 SMMU、命令处理器、中断。内存管理、进程隔离和用户接口用上游的 `drivers/Adreno740`，命令环和 SMMU 上下文是自己写的。硬件之外的计算是纯 C，在 `tests/` 里有电脑上的测试 |
| `package/Common` | 各驱动共用的寄存器访问函数 |
| `scripts/` | 编译上面各部分，并对照内核缓存核对苹果驱动的布局 |

## 诊断用的启动参数

写在 `src/uefi/build.sh` 的附加参数里，默认都不开。输出进内核日志；数据卷可写时，系统日志里也有一份。

| 参数 | 作用 |
|---|---|
| `autoreset=N` | N 秒后重启并回到 TWRP |
| `gts7l-watchdog=N` | 打开硬件看门狗：整机卡死 N 秒（15 到 30）后复位 |
| `gts7l-watchdog-stop=N` | 测试用：N 秒后不再给看门狗清零，它应当随后复位 |
| `gts7l-late=N` | 手写笔、保护壳和麦克风的驱动推迟 N 秒启动。同一轮测试多项功能时用，万一其中一个让整机停住，前面的结果已经留下 |
| `gts7l-last=1` | 重启前（包括内核崩溃）把最后的日志写进 `ipados-hashes` 分区末尾的 64 块，用 `src/remote/record.py` 在 TWRP 里取回。这些块不属于任何文件系统。下次开机时它会先存成数据分区里的普通文件 `gts7l-last.txt`。平板重启会断电，内存里的日志留不下来 |
| `gts7l-shutdown=N` | 关机的期限：系统宣布关机后 N 秒还没有结束而且没有进展，就由内核收尾：停止接受读写，做完已经接受的，写回闪存的缓存，然后断电（选的是重启就重启）。仍有进展时最多多等 30 秒。0 只记录时间（默认） |
| `gts7l-shutdown-keep=1` | 关机时不卸载只读的系统卷，避免拆开根目录时 panic |
| `gts7l-shutdown-hold=1` | 测试用：一直打开数据卷里的一个文件，让关机停在卸载，检查期限 |
| `gts7l-poweroff=N` | 1：开机和关机时记录电源芯片在放开 PS_HOLD 时的动作（4 断电，7 冷重启），只读。2：关机前把它改成断电，重启时不改 |
| `gts7l-restart-menu=1` | 在 iPadOS 里关机或重启之后，下次开机到系统选择菜单，不进 TWRP。死机和自动重启不受影响。写成 UNIX 秒数时只在那之前有效 |
| `gts7l-power=1` | 启用时钟、电量、温度和侧面按键；2 不碰硬件，发布一个测试用的电池 |
| `gts7l-pcie=N` | PCIe 启动到第几步：1 只读状态，2 供电，3 控制器和 PHY，4 建立链路并读出网卡编号，5 读网卡的寄存器；0 关闭（默认） |
| `gts7l-wifi=N` | 1 启动网卡并提供 `en0`；2 另外每 30 秒扫描一次，日志里只有网络数量和最强信号，没有名称；3 只启动网卡，不提供 `en0`；0 关闭（默认） |
| `gts7l-wifi-only=名称` | 测试用：只列出并只允许加入这一个网络，无人值守时不会误连别人的网络 |
| `gts7l-wifi-log=掩码` | 打开 ath11k 的调试日志，数值是它的 `ath11k_debug_mask` |
| `gts7l-bluetooth=N` | 1 只启动蓝牙芯片；2 另外交给 iPadOS 使用；0 关闭（默认） |
| `gts7l-dsp=N` | 协处理器启动到第几步：1 只读状态，2 供电，3 装载固件并启动，4 等它就绪，5 GLINK 通道，6 消息网络和服务列表，并回答 ADSP 的服务查询（麦克风需要这一级），7 给传感器进程提供文件，8 读传感器，采样率按系统的要求（`Gts7lMotion`），没有程序需要时停下，平时用这一级；9 供测试：没有程序需要也采样，并把读数、文件请求和状态写进日志；0 关闭（默认） |
| `gts7l-dsp-use=N` | 开机时启动哪一颗：1 传感器处理器（默认），2 音频处理器，3 两颗，0 等别的驱动需要时才启动 |
| `gts7l-mic=N` | 内置麦克风启动到第几步：1 只读 SMMU 登记表，2 启动 ADSP 并逐个询问音频服务（另外需要 `gts7l-dsp=6`），3 请 ADSP 供电供时钟，4 读引脚和时钟寄存器，5 设置麦克风和解调器，6 启动音频端口，7 自检：内核用真正的麦克风录 10 秒，每秒记录两只麦克风各自的音量，再把增益从平时的 1 dB 升到 18 dB 又改回、依次停掉两只麦克风的时钟作对比，不需要有人说话，8 交给 iPadOS；0 关闭（默认）。1 到 7 做完后恢复原状，不向 iPadOS 登记麦克风。每一级用的都是真正的麦克风，测试音是下面的 `gts7l-audio=1`。平板实测：第 8 级用语音备忘录录了 17 秒环境声，文件完整（v139）；说话的音量还没有量过 |
| `gts7l-mic-supply=0` | 不打开主麦克风的 1.8 V 供电（`ldoc4`），只读它的状态。默认会打开，并且一直开着，与安卓相同。平板实测：关着时主麦克风没有声音，打开后就有。没有声音的一路不会交给系统，自动换成另一路 |
| `gts7l-audio=1` | 测试用：向 iPadOS 登记一个麦克风，内容是 439 Hz 的测试音，不碰硬件，模拟器里也能用 |
| `gts7l-audio-out=1` | 另外登记一个没有声音的扬声器，不管有没有麦克风。没有输出端时 iPadOS 录音不正常，它也给音频系统提供时钟 |
| `gts7l-dsp-light=N` | 1 启动传感器处理器之前打开光线传感器的 2.9 V 供电（`ldoa10`，安卓里一直开着，默认）；0 不打开，只记录它的状态，这时找不到光线传感器 |
| `gts7l-health=1` | 每 2 秒把温度、电量和频率记进 `gts7l-health.txt`。写 2 到 60 时仍然每 2 秒记一条，攒着每 N 秒写一次盘；突然断电最多丢最后 N 秒 |
| `gts7l-trace=N` | 记录进程号不大于 N 的进程的系统调用 |
| `gts7l-stuck=名称/名称` | 报告这些程序里停住超过 10、30、90、270 秒的线程和调用栈，用 `src/system/stuck.py` 换成函数名。最多同时记录 512 个线程，出现 `STUCK table full` 时记录不全 |
| `gts7l-paths=程序名:文字` | 记录这个程序对路径含这段文字的文件做的调用、结果和调用栈，调用栈同样用 `stuck.py` 解读 |
| `gts7l-top=N` | 每 N 秒报告占用 CPU 最多的进程，以及内存、压缩和交换文件的用量 |
| `gts7l-cpufreq=N` | 1 记录 CPU 频率表和实测频率；2 另外切到最高频；3 三级缓存也切到最高频；4 启动后处理器改为跟随负载；5 三级缓存也跟随；6 内存带宽也跟随，需要 `gts7l-memory-bus=1`。14 到 16 是 4 到 6 的模拟，不碰硬件，模拟器只能用这几个 |
| `gts7l-cpufreq-climb=N` | 从 `gts7l-cpufreq=4` 开始每 N 秒升一级，直到 6，每级测一次内存速度。用于一次启动试完三级 |
| `gts7l-placement=N` | 每 N 秒报告各类线程在大小核上占用的时间和排队的时间（`PLACEMENT`），跟随负载时还有各档频率占的时间（`FREQUENCY`） |
| `gts7l-idle-flush=N` | 1 核心每次空闲前清空一级缓存，内核原来的做法（默认）；0 不清空，直接等待中断，与 Linux 相同。还没有在平板上比较过 |
| `gts7l-sched=1` | 小核都忙时，后台线程可以借用空闲的大核 |
| `gts7l-sched-test=N` | 测试用：在允许和不允许借用之间交替，各制造 N 次负载，每次约 7 秒，报告任务落在哪种核心上、界面线程被耽误多久（`SCHEDULER`） |
| `gts7l-memory-bus=1` | 为处理器到内存的总线申请最高带宽。和 PCIe 用同一个投票硬件，需要 `gts7l-pcie` 或 `gts7l-wifi` |
| `kern.swap_all_apps=1`、`vm_compressor=4` | 内核自带的参数，两个一起用：打开内存压缩和交换文件 |
| `gts7l-swap=1` | 数据分区挂载后就让内核建好交换文件，不等到内存紧张 |
| `gts7l-touch=N` | 1 启用触摸屏；2 不碰硬件，只向系统登记设备，供模拟器测试 |
| `gts7l-pen=N` | 手写笔走到第几步：1 只读供电和引脚，2 供电，3 读芯片型号，4 交给系统使用；9 不碰硬件，只登记设备，供模拟器测试；0 关闭（默认） |
| `gts7l-cover=N` | 保护壳：1 只记录传感器的变化，2 交给系统；9 不碰硬件，只登记设备；0 关闭（默认） |
| `gts7l-motion=N` | 1 向系统登记方向、运动和光线传感器，数据由传感器驱动提供；没有数据时，同时按两个音量键转 90 度。2 不需要传感器，模拟一台慢慢转动的平板，供测试；0 关闭（默认） |
| `gts7l-motion-period=N` | `gts7l-motion=2` 时每 N 秒转 90 度，默认 20；0 只用音量键 |
| `gts7l-backlight=N` | 1 只记录显示总线的状态；2 改变几次亮度并从面板读回核对；3 把亮度调节交给系统（默认），模拟器里没有面板，只记录系统的请求；4 同 3，但系统用尼特计算亮度，自动亮度需要这个；0 关闭 |
| `gts7l-gpu=N` | GPU 启动到第几步：1 读命令数据库，3 供电，4 GMU 时钟，5 GMU 固件，6 图形核心供电，7 命令处理器，8 退出安全模式并写内存，9 接上中断并登记 GPU 服务，10 登记 iPadOS 的 Metal 能找到的加速器；0 关闭 |
| `gts7l-gpu-speed=N` | GPU 频率档位，1 到 7 对应 305、400、441.6、490、525、587、670 MHz，默认 7 |
| `gts7l-gpu-reduce=N` | 启动后把 GPU 降低 N 档，一分钟后恢复，用来检查过热降频。只用于测试 |
| `gts7l-gpu-gate=0` | 不使用时钟门控。默认开启，空闲的单元自动停掉时钟 |
| `gts7l-gpu-hang=1` | 启动时故意让 GPU 停住一次、再越权写一次受保护的寄存器，检查复位后能否继续工作。只用于测试 |
| `gts7l-touch-demo=N` | 从第 N 秒起，每 10 秒自动上滑、左滑、点按一次；0 关闭 |
| `gts7l-script=步骤/步骤` | 按时间表操作并截图，没有人在平板旁边时用。`t秒` 只截图，`t秒:横.纵` 点一下，`t秒:横.纵.次数` 连点，`t秒:w文字` 在竖屏英文键盘上打字（小写字母、句点，`G` 表示前往），`t秒:横.纵.横.纵[.毫秒]` 滑动，`t秒:p横.纵.横.纵[.毫秒]` 用手写笔画一笔，`t秒:p横.纵` 在那里悬停并按一下笔的侧键，`t秒:n1`、`t秒:n0` 让笔停在屏幕上方、离开，`t秒:n2` 在手指滑动途中让笔靠近，`t秒:c1`、`t秒:c0` 合上、打开保护壳，`t秒:k按键.毫秒` 按住实体按键（`k2.4000` 出现关机滑块）；坐标按 1600×2560，每步 3 秒后截图。用 `src/remote/shots.py` 取回 |
| `gts7l-color=0` | 不做颜色校正。默认开启，把 sRGB 换算到屏幕的色域 |
| `gts7l-flip=N` | 1 只记录显示控制器的状态；2 两块画面轮流显示，在屏幕刷新的间隙切换；3 屏幕直接读系统画好的画面，不再复制 |
| `gts7l-apps=0` | 不显示系统卷里的预装应用（天气、备忘录等） |
| `gts7l-memlimit-extra=N` | 小服务的内存上限在原值上增加 N MB，默认 64，用来容纳 Metal 插件；0 恢复原值 |

## Wi‑Fi 驱动的来源

硬件驱动是 Linux 的 ath11k、mac80211 和 cfg80211（GPL‑2.0 或 ISC），由上游组件 `Ath12kWifi` 的兼容层接到 XNU。这些源码不在本仓库里，编译时从上游组件的下载目录读取；没有它们时会停下，写明 `WIRELESS=none` 才编译没有无线的内核。对 ath11k 的改动写在 `scripts/build-gts7l-wifi.py` 的 `CHANGES` 里，编译时套用，不改动下载的文件。**带有 Wi‑Fi 的内核包含 GPL 代码，和苹果的内核组件链接在一起，只能自己使用，不能分发。**

固件（`amss.bin`、`m3.bin`、`board.bin`）取自平板自己的分区备份，放在 `t870/firmware/wifi/qca6390`，不在仓库里。

不依赖硬件的部分用 `package/Gts7lWifi/tests/run.sh` 在电脑上检查。

## 蓝牙固件

固件 `htbtfw20.tlv` 和设置 `htnv20.bin` 取自平板自己的分区备份，放在 `t870/firmware/bt`，不在仓库里；没有它们时会停下，写明 `WIRELESS=none` 才编译没有无线的内核。协议部分用 `package/Gts7lBluetooth/tests/run.sh` 检查。

## 协处理器

固件 `slpi.*` 和 `adsp.*` 取自平板自己的分区备份，放在 `t870/firmware/slpi` 和 `t870/firmware/adsp`；传感器配置 `sns_reg_config` 和 `config/*.json` 取自 vendor 分区的 `etc/sensors`，放在 `t870/firmware/dsp`。都不在仓库里；没有它们时照样能编译，驱动在需要它们之前停下。三者使 boot 镜像增加约 15 MB。传感器的出厂校准在 `persist` 分区，这里不读取，所以读数未经校准。协议部分用 `package/Gts7lDsp/tests/run.sh` 在电脑上检查。

## GPU 固件

GPU 需要三个固件：`a650_gmu.bin`、`a650_sqe.fw`、`a650_zap`。它们取自平板自己的分区备份，放在 `t870/firmware/gpu`，编译时由 `scripts/build-gts7l-gpu.py` 装进内核。仓库里没有这些文件；缺少时照样能编译，驱动会在用到它们之前停下。

GMU 运行过之后再重启，ramoops 里的内核日志会丢失（原因未查明，先停 GMU 也一样）。这时从数据卷取系统日志，里面也有内核的输出。

## 内存布局

Bootloader 上报的三段内存中，后两段首尾相接：`0xc0000000`–`0x280000000`，共 7 GiB。安全监控、TIMA、RKP、协处理器固件和 framebuffer 都在第一段（`0xbbb00000` 以下），所以 XNU 只用后两段，不需要在内核里处理第一段的大量保留区。

这 7 GiB 都是内核的窗口。`0x100000000` 起、长 `0x0ad00000` 的 sec_debug 转储区在中间，不能使用：引导时由 DarwinBoot 列进 `/chosen/darwinboot-memory-excluded`（`board.toml` 的 `owned_memory_excluded_ranges`），补丁 `patches/xnu/memory-holes.patch` 让内核不映射、不分配这些页。DarwinBoot 自动计算窗口时只看 4 GiB 以上的内存，所以要用 `window-auto=0` 和 `owned_memory_floor` 指定。

最初只给 896 MiB。iPadOS 能启动，但空闲内存只剩约 6 MiB，系统文件的内存页反复被丢弃又读回，非常慢。
