#!/usr/bin/env bash
# 分区和写入工具的测试，在 WSL 里运行。都用临时目录里的普通文件，不需要 root，不接触平板。
# 在模拟磁盘上用真的内核演练一遍见 ../rehearse.sh
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
python3 -B plan_test.py
python3 -B image_test.py
bash verify_test.sh
bash on_pad_test.sh
bash write_system_test.sh
