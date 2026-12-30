# 内核构建

在 WSL 里编译 iPadOS 17.7.11（21H461）内核，设备层用 [`src/device`](../device/README.md)。只做编译，不接触平板。

```sh
bash src/kernel/build.sh setup   # 取上游源码，放好输入
bash src/kernel/build.sh build   # 编译
```

默认目录 `~/unixnu`，产物在 `UniXNU/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi/kernel/kernel.macho`。可用 `WORK`、`JOBS` 改目录和并行数。旁边的 `build.txt` 记录内核和它所用源码的摘要，打包时核对。

- 缺少 Wi-Fi 的上游组件，或者缺少 Wi-Fi、蓝牙的固件时会停下。只测试其余部分时写 `WIRELESS=none`。
- 日用镜像需要协处理器的固件，编译时写 `GTS7L_DSP_FIRMWARE=slpi,adsp,files`。

上游版本固定在 `build.sh`（UniXNU `8d507ac`）和 `src/device/unixnu.lock`（其余来源）。

## 需要先准备

- WSL 中的 UniXNU 工具链（`/opt/unixnu-linux`）。
- `third-party/ipsw/` 里的 IPSW。
- `third-party/xnu-listings/` 里的三个目录列表。UniXNU 用未登录的 GitHub API 取它们，容易超出次数限制，所以用 `gh` 先取好：

```sh
R=repos/apple-oss-distributions/xnu/contents; D=third-party/xnu-listings
gh api "$R/iokit/DriverKit?ref=xnu-10063.121.3" > $D/xnu-driverkit-10063.121.3.json
gh api "$R/iokit/DriverKit/crypto?ref=xnu-10063.121.3" > $D/xnu-driverkit-crypto-10063.121.3.json
gh api "$R/EXTERNAL_HEADERS/TrustCache?ref=xnu-8796.101.5" > $D/xnu-trustcache-8796.101.5.json
```
