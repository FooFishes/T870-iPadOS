#!/usr/bin/env bash
# 打包工具的测试，在 WSL 里运行。只用临时目录里的文件
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
python3 -B kernel_args_test.py
python3 -B select_dtb_test.py
bash build_test.sh
