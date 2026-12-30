#!/usr/bin/env bash
# 在电脑上检查存储驱动里不接触硬件的部分。ufs_port_test 另用 ThreadSanitizer 运行一次，检查多个线程同时读写时的交接
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
build() { local sanitize=$1 name=$2; shift 2; ${CC:-gcc} -std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize="$sanitize" -I. "tests/$name.c" "$@" -o "$OUT/$name-${sanitize%%,*}" -pthread; }
build address,undefined ufs_core_test UfsCore.c & build address,undefined root_policy_test RootPolicy.c &
build address,undefined ufs_port_test UfsPort.c UfsCore.c & build thread ufs_port_test UfsPort.c UfsCore.c &
for job in $(jobs -p); do wait "$job"; done
for name in ufs_core_test-address root_policy_test-address ufs_port_test-address ufs_port_test-thread; do setarch -R "$OUT/$name" | tail -1; done   # -R：ThreadSanitizer 在地址随机化较强的内核上不能启动
