# src

开发过程中的代码。

| 目录 | 内容 |
|---|---|
| [`dashboard/`](dashboard/) | 项目总览页面。更新文档后运行 `python src/dashboard/build.py` 重新生成 `data.json`，再更新 [Artifact](https://claude.ai/artifact/LxiAaY5RDEdSB3KYXPS2K1) |
| [`device/`](device/) | 自己编写的 T870 设备层 |
| [`kernel/`](kernel/) | 在 WSL 里编译内核的脚本和说明 |
| [`remote/`](remote/README.md) | 对平板运行 adb，自动判断平板接在本机还是 MacBook 上 |
| [`devlog/`](devlog/) | 执行命令并留存日志。`python src/devlog/devlog.py serve` 启动实时页面 http://127.0.0.1:8870 ，`run "标题"` 执行 stdin 里的脚本 |

- 上游 UniXNU 及其子模块不复制到这里，版本固定在 [`ref/README.md`](../ref/README.md)。
- 从其他仓库改编的文件，保留原许可证和版权声明，并注明来源提交。
