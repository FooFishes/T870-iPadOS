#!/bin/sh
# 在 Linux 上编译并运行协议部分的测试
set -e
cd "$(dirname "$0")"
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
${CC:-gcc} -std=gnu11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all bluetooth_protocol_test.c ../BluetoothProtocol.c -o "$work/test"
"$work/test" "${1:-../../../../../t870/firmware/bt}"
