# 参考资料

这里放笔记和索引，不复制他人仓库。下表的提交是 2026-12-29 调研时查看的版本。

## 参考仓库

| 仓库 | 提交 | 用途 |
|---|---|---|
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | [`8d507acef18c`](https://github.com/UniXNU/UniXNU/tree/8d507acef18c003e276199af3a72edecf27fa881) | 上游框架、构建工具和文档 |
| [randwardatake/unixnu-gts7lwifi](https://github.com/randwardatake/unixnu-gts7lwifi) | [`d7859eb3cf50`](https://github.com/randwardatake/unixnu-gts7lwifi/tree/d7859eb3cf5030291e1bfcde6f9e34cae4f05825) | 同型号的移植。只用来试编工具链和对照结果，不复制代码；启动记录在 `docs/STATUS.md` |
| [randwardatake/mu-silicium-gts7lwifi](https://github.com/randwardatake/mu-silicium-gts7lwifi) | [`a6cec4956148`](https://github.com/randwardatake/mu-silicium-gts7lwifi/tree/a6cec495614864373ddb1acbb0996026af1b447e) | T870 的 Mu‑Silicium UEFI 改动 |
| [vdgithubgo/firmware-gts7lwifi](https://github.com/vdgithubgo/firmware-gts7lwifi) | [`a547bb0c88e2`](https://github.com/vdgithubgo/firmware-gts7lwifi/tree/a547bb0c88e228cf13758797511da7d223fedf52) | T870 的另一套 UEFI（edk2‑msm），未经真机验证；内存映射和按键资料可参考 |
| [rui12366B/UniXNU-gts7xlwifi](https://github.com/rui12366B/UniXNU-gts7xlwifi) | [`c7e2944c1512`](https://github.com/rui12366B/UniXNU-gts7xlwifi/tree/c7e2944c15122790c0bf8bcef392e2e7f3686793) | S7+（SM‑T970）设备仓库，驱动最完整 |
| [llywll/unixnu-gts7xlwifi](https://github.com/llywll/unixnu-gts7xlwifi) | [`c1e252e36f6d`](https://github.com/llywll/unixnu-gts7xlwifi/tree/c1e252e36f6d102d975cd322f70e6a3ae5a3b168) | S7+ 移植，含 Windows/WSL 构建记录 |
| [AKhilRaghav0/UniXNU-gts7xlwifi-ipados27](https://github.com/AKhilRaghav0/UniXNU-gts7xlwifi-ipados27) | [`52f6ddf30875`](https://github.com/AKhilRaghav0/UniXNU-gts7xlwifi-ipados27/tree/52f6ddf308757c19e5ef782fb1bfa8db10b8f19a) | S7+ 的 iPadOS 27 实验，已暂停 |
| [7HE-W0R1D/UniXNU-pipa-macos27](https://github.com/7HE-W0R1D/UniXNU-pipa-macos27) | [`de805df2780d`](https://github.com/7HE-W0R1D/UniXNU-pipa-macos27/tree/de805df2780dd0924fc9b055582ff31e22623b6a) | 小米平板 6 的 macOS 27.3，后续做 macOS 时参考 |

SM8250 公共层使用 [FFT-infra/UniXNU-sm8250-common](https://github.com/FFT-infra/UniXNU-sm8250-common) 的 `166235ec2480ff0992627b7aafa15c65ce6b4efa`，由 [`src/device/feeds.toml`](../src/device/feeds.toml) 固定。

## UniXNU 文档

- [构建环境](https://unixnu.com/zh/guide/requirements)
- [移植步骤](https://unixnu.com/zh/porting/steps)
- [UEFI 固件](https://unixnu.com/zh/porting/uefi-firmware)
- [启动验证顺序](https://unixnu.com/zh/porting/bring-up)
- [日志抓取](https://unixnu.com/zh/porting/log-capture)

## 笔记

- [T870 硬件与启动资料](t870-hardware.md)
