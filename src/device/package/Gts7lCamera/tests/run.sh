#!/usr/bin/env bash
# 相机里不接触硬件的部分，在电脑上测试
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
check() { # 名称 源文件…
  gcc -std=gnu11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined "$1-test.c" "${@:2}" -lm -o "$out/$1"
  "$out/$1"
}
check camera-logic ../CameraLogic.c ../Pattern.c
check turns ../Turns.c
check replace ../Replace.c
check flow ../plugin/Flow.c
check develop ../Pattern.c ../plugin/Develop.c ../plugin/Exposure.c
python3 -B settings-test.py
python3 -B jpeg-test.py
