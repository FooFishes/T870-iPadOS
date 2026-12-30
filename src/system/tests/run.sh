#!/usr/bin/env bash
# 制作系统盘、数据卷和读取系统日志的脚本，在 WSL 里测试。只用临时目录里的文件
set -euo pipefail
cd "$(dirname "$0")"
for test in *_test.py; do python3 -B "$test"; done
