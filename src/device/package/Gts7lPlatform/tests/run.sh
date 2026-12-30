#!/usr/bin/env bash
# 在电脑上检查调频和关机期限的计算，以及停住的线程的记录
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
flags=(-Wall -Wextra -Werror -fsanitize=address,undefined)

calculation() { ${CC:-gcc} -std=gnu11 "${flags[@]}" -I. "tests/$1.c" "$2" -o "$OUT/$1" && "$OUT/$1" | tail -1; }
trace() {
  # 内核的头文件都换成 tests/fake/kernel.h
  local header
  for header in IOKit/IOLib.h IOKit/IOLocks.h pexpert/pexpert.h sys/errno.h sys/proc.h sys/proc_info.h sys/systm.h kern/clock.h kern/thread.h; do
    mkdir -p "$OUT/include/${header%/*}"; echo '#include "kernel.h"' > "$OUT/include/$header"
  done
  ${CXX:-g++} -std=gnu++17 -O1 "${flags[@]}" -pthread -I "$OUT/include" -I tests/fake tests/syscall_trace_test.cpp "${1:-SyscallTrace.cpp}" -o "$OUT/trace" && "$OUT/trace"
}

# 互不相关，同时进行
jobs=()
calculation cpu_governor_test CpuGovernor.c & jobs+=($!)
calculation shutdown_test ShutdownLogic.c & jobs+=($!)
trace "$@" & jobs+=($!)
status=0; for job in "${jobs[@]}"; do wait "$job" || status=1; done
exit $status
