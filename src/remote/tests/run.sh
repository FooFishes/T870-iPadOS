#!/usr/bin/env bash
# 取回截图的脚本，在 WSL 里测试。平板由假的命令代替
set -euo pipefail
cd "$(dirname "$0")"
for test in *_test.py; do python3 -B "$test"; done
