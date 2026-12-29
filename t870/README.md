# t870

自己这台 SM‑T870 的设备资料与移植过程，不放他人资料。

| 路径 | 内容 | 提交 |
|---|---|---|
| [`hardware.md`](hardware.md) | 硬件、内存、分区实测 | 是 |
| [`MANIFEST.toml`](MANIFEST.toml) | 下列本机文件的清单 | 是 |
| `backup/` | GPT 与分区备份 | 否 |
| `firmware/` | 从平板提取的固件 | 否 |
| `device-tree/` | 从平板导出的设备树 | 否 |
| `logs/` | 命令、输出和启动日志，由 [`devlog`](../src/devlog/) 写入，可能含设备标识 | 否 |

`backup/` 含 EFS 等设备唯一数据，丢失后可能无法重新获得。请在另一块磁盘再存一份，不要上传。

他人资料在 [`ref/`](../ref/README.md)，代码在 [`src/`](../src/README.md)。
