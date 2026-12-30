#!/usr/bin/env bash
# 分区和写入工具的测试，在 WSL 里运行。都用临时目录里的普通文件，不需要 root，不接触平板。
# 在模拟磁盘上用真的内核演练一遍见 ../rehearse.sh
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
tests=(plan_test.py image_test.py verify_test.sh write_system_test.sh) running=() bad=0
for test in "${tests[@]}"; do
  if [[ $test = *.py ]]; then run=(python3 -B "$test"); else run=(bash "$test"); fi
  "${run[@]}" > "$work/$test" 2>&1 &
  running+=($!)
done
for i in "${!tests[@]}"; do
  wait "${running[$i]}" || bad=1
  cat "$work/${tests[$i]}"
done
bash on_pad_test.sh || bad=1    # 它自己会同时运行几组
exit $bad
