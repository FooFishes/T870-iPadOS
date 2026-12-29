# 内核构建

在 WSL 里从零编译 iPadOS 17.7.11（21H461）内核。只做编译，不接触平板。

```sh
bash src/kernel/build.sh setup   # 取源码、套补丁、放好输入
bash src/kernel/build.sh first   # 第一份内核，供第二步作参考
bash src/kernel/build.sh full    # 完整内核
```

默认目录 `~/unixnu`，产物在 `UniXNU-base/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi/kernel/kernel.macho`。可用 `WORK`、`JOBS` 改目录和并行数。

## 固定的版本

| 源码 | 版本 | 说明 |
|---|---|---|
| `randwardatake/unixnu-gts7lwifi` | `d7859eb` | 参考移植的设备仓库 |
| `UniXNU/UniXNU` | `4144043a` | 参考作者的三个主机补丁都能套用；当前主线不行。作者记录的 `62be7bc` 不在公开历史里 |
| `UniXNU/Ath12kWifi` | `28de7b9` | Wi‑Fi 模块，依赖由它自己的脚本锁定并校验 |
| `Project-Silicium/Mu-Silicium` | `e97f9b0` | 目前只用到其中的 `Font.h` |

## 需要先准备

- WSL 中的 UniXNU 工具链（`/opt/unixnu-linux`）。
- `third-party/ipsw/` 里的 IPSW、`t870/firmware/` 里的本机固件。
- `third-party/xnu-listings/` 里的三个目录列表。UniXNU 用未登录的 GitHub API 取它们，容易超出次数限制，所以用 `gh` 先取好：

```sh
R=repos/apple-oss-distributions/xnu/contents; D=third-party/xnu-listings
gh api "$R/iokit/DriverKit?ref=xnu-10063.121.3" > $D/xnu-driverkit-10063.121.3.json
gh api "$R/iokit/DriverKit/crypto?ref=xnu-10063.121.3" > $D/xnu-driverkit-crypto-10063.121.3.json
gh api "$R/EXTERNAL_HEADERS/TrustCache?ref=xnu-8796.101.5" > $D/xnu-trustcache-8796.101.5.json
```

## 为什么分两步

触摸和屏幕的库在编译时要读一份已有的内核作参考。`first` 先编出不含屏幕、显卡、USB、Wi‑Fi 的内核，`full` 再用它编完整版。`first` 的过程中会有一次预期的失败（`No reference candidate available`），脚本会自动继续。

## 对参考移植的改动

只在 WSL 的本地副本里提交，不发布：

- `build-t970-wifi.py`：原来用 Homebrew 找 LLVM，改用系统的 LLVM。
- `build-sheng-sd.py`：源码没进构建树时会生成空库并返回成功，改为从设备仓库取源码；`build.sh` 另外检查是否有空库。

## 目前不能用于启动

- **根分区签名策略是占位的**，由 64 KiB 空镜像生成。正式的要等系统镜像做好后用自己的密钥生成。
- **内存布局和分区还是参考移植的值**，与本机不同，见 [`t870/hardware.md`](../../t870/hardware.md)。
- 蓝牙没有编入，缺少 `QcaBluetooth` 模块。
