# third-party

存放第三方系统文件。这些文件体积大或受版权保护，**只留在本机**；Git 只跟踪本说明和 [`MANIFEST.toml`](MANIFEST.toml)。

| 目录 | 内容 | 获取方式 |
|---|---|---|
| `ipsw/` | iPadOS IPSW 及提取物 | Apple 官方服务器 |
| `firmware/` | GPU、Wi‑Fi、蓝牙、ADSP 固件 | 从自己的平板提取 |
| `device-tree/` | 原厂设备树 | 从自己的平板导出 |
| `stock/` | 三星原厂固件包 | 与自己平板的地区和版本对应 |
| `backup/` | 平板分区备份 | 从自己的平板备份 |

`backup/` 含 EFS 等设备唯一数据，丢失后可能无法重新获得，请在另一块磁盘再存一份，不要上传。

添加文件后，更新清单中的 `status` 和 `sha256`。
