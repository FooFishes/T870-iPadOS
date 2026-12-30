#!/usr/bin/env bash
# 打包工具的测试，在 WSL 里运行。只用临时目录里的文件
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
# 几部分互不相关，同时进行
jobs=(); for test in "python3 -B kernel_args_test.py" "python3 -B select_dtb_test.py" "python3 -B manifest_test.py" "bash build_test.sh"; do $test & jobs+=($!); done
status=0; for job in "${jobs[@]}"; do wait "$job" || status=1; done
exit $status
