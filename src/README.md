# src

移植用到的全部代码。

| 目录 | 内容 |
|---|---|
| [`device/`](device/README.md) | 设备层：驱动、内核补丁、设备树、启动参数 |
| [`uefi/`](uefi/README.md) | 自己的 UEFI，以及打包 boot 镜像 |
| [`dualboot/`](dualboot/README.md) | 系统选择菜单，把安卓和 iPadOS 合成一个 boot 镜像 |
| [`kernel/`](kernel/README.md) | 在 WSL 里编译内核；取出并打包 App Cryptex |
| [`metal/`](metal/README.md) | 编译和安装 Metal 插件 |
| [`system/`](system/) | 制作系统盘（`make-disk.py`）和数据卷（`make-data.sh`），检查 `.ipa`（`ipa.py`），读 APFS 和系统日志，把停住的线程换成函数名（`stuck.py`） |
| [`partition/`](partition/) | 缩小 `userdata`、建立分区（`plan.py`、`on-pad.sh`）、写入系统（`write-system.sh`）、在电脑上演练（`rehearse.sh`） |
| [`apps/`](apps/README.md) | 安装第三方应用，开发中 |
| [`remote/`](remote/README.md) | 对平板运行 adb，自动判断它接在哪台电脑上；测试镜像（`test-boot.sh`），取回日志和截图 |
| [`devlog/`](devlog/) | 执行命令并留存日志。`python src/devlog/devlog.py serve` 启动实时页面 http://127.0.0.1:8870 ，`run "标题"` 执行标准输入里的脚本 |
| [`dashboard/`](dashboard/) | 项目总览页面。更新文档后运行 `python src/dashboard/build.py` 重新生成 `data.json`，再更新 [Artifact](https://claude.ai/artifact/LxiAaY5RDEdSB3KYXPS2K1) |

没有单独说明的脚本，用法写在文件开头。不依赖硬件的部分都有电脑上的测试，入口是各目录里的 `tests/run.sh`。

- 上游 UniXNU 及其子模块不复制到这里，版本固定在 [`kernel/build.sh`](kernel/build.sh) 和 [`device/unixnu.lock`](device/unixnu.lock)。
- 从其他仓库改编的文件，保留原许可证和版权声明，并注明来源提交。
