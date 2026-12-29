# 远程调试

平板可以接在本机，也可以接在 MacBook 上，两种方式用同一条命令，随时切换：

```sh
bash src/remote/pad.sh where          # 平板在哪里
bash src/remote/pad.sh shell id       # 之后的参数与 adb 相同，push 和 pull 直接使用本机路径
```

接在 MacBook 上时，脚本经 Tailscale 建立一条临时 SSH 隧道，使用 MacBook 的 adb。端口只监听两边的 `127.0.0.1`，命令结束就关闭。两边的 adb 版本要一致，否则会互相重启服务。

## 准备

- 本机 `~/.ssh/config` 里有主机 `t870-mac`，使用专用密钥 `id_ed25519_t870_macbook`。要取消授权，删除 MacBook 的 `~/.ssh/authorized_keys` 中以 `t870-remote` 结尾的一行。
- MacBook 打开“远程登录”，用 Homebrew 安装 `android-platform-tools`；使用期间接电源，并运行 `caffeinate -dims`。

## 限制

Odin 只有 Windows 版。首次写入和恢复演练要把平板直接接到本机。
