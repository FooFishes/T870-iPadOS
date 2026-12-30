#!/bin/sh
# 在 Linux 上编译并运行不接触硬件的部分
set -e
cd "$(dirname "$0")"
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
build="${CC:-gcc} -std=gnu11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all"
$build audio_ring_test.c ../AudioRing.c -o "$work/ring" -lm
"$work/ring"
$build mic_link_test.c ../MicLink.c -o "$work/link"
"$work/link"
$build tx_macro_test.c ../TxMacro.c -o "$work/macro"
"$work/macro"
