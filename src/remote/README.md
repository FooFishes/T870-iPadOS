# 远程调试

平板可以接在本机，也可以接在远程电脑上，两种方式用同一条命令，随时切换：

```sh
bash src/remote/pad.sh where          # 平板在哪里
bash src/remote/pad.sh shell id       # 之后的参数与 adb 相同，push 和 pull 直接使用本机路径
PAD_SSH=t870-mac bash src/remote/pad.sh where    # 接在 MacBook 上时
```

`record.py` 取回内核重启前写进闪存的最后日志，用法见文件开头。

`shots.py` 取回平板按 `gts7l-script` 自己截的图，存成 PNG，用法见文件开头。有一个文件读不全时，其余的照样取回，最后报告缺少的并返回非 0。测试：在 WSL 里运行 `python3 src/remote/tests/shots_test.py`。

接在远程电脑上时，脚本经 Tailscale 建立一条临时 SSH 隧道，使用那台电脑的 adb。端口只监听两边的 `127.0.0.1`，命令结束就关闭。两边的 adb 协议版本要一致，否则会互相重启服务。

## 远程电脑

两台电脑使用同一把专用密钥 `id_ed25519_t870_macbook`，主机名写在本机的 `~/.ssh/config`。

| 主机名 | 电脑 | 用途 | 取消授权 |
| --- | --- | --- | --- |
| `t870-win`（默认） | Windows 笔记本 | 有 Odin，用于写入和恢复 | 删除 `~\.ssh\authorized_keys` 和 `C:\ProgramData\ssh\administrators_authorized_keys` 中以 `t870` 结尾的一行 |
| `t870-mac` | MacBook | 日常 adb 调试 | 删除 `~/.ssh/authorized_keys` 中以 `t870-remote` 结尾的一行 |

- Windows：开启 OpenSSH 服务器，防火墙只允许 `100.64.0.0/10`；安装 adb 和三星 USB 驱动。`authorized_keys` 只能由 SYSTEM、管理员和本人访问，否则 SSH 会忽略它。
- MacBook：打开“远程登录”，用 Homebrew 安装 `android-platform-tools`。
- 使用期间接电源，不要休眠。

## 限制

Odin 是图形界面程序，只有 Windows 版，需要有人在那台电脑前操作。进入下载模式和 TWRP 也要有人按平板的实体键。
