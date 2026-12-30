#!/usr/bin/env bash
# “安装”应用里不依赖系统框架的部分，在电脑上测试
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
flags=(-g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
gcc "${flags[@]}" macho_scan_test.c ../Installer/macho_scan.c -o "$work/scan"
"$work/scan" | tail -1
gcc "${flags[@]}" -D_GNU_SOURCE -pthread -Wl,--wrap=write,--wrap=read,--wrap=fsync,--wrap=rename import_file_test.c ../Installer/import_file.c -o "$work/import"
"$work/import" "$work"
