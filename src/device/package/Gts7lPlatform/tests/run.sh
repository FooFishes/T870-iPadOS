#!/usr/bin/env bash
# 在电脑上检查调频和关机期限的计算、重启记录的排列、在内核里写文件、停住的线程的记录，以及显示在别处的文件夹
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
flags=(-Wall -Wextra -Werror -fsanitize=address,undefined)

calculation() { ${CC:-gcc} -std=gnu11 -D_GNU_SOURCE "${flags[@]}" -I. "tests/$1.c" "$2" -o "$OUT/$1" && "$OUT/$1" | tail -1; }
files() {
  # KernelFile.cpp 的内核头文件都换成 tests/FakeVnode.h
  local header
  for header in IOKit/IOLib.h sys/{fcntl,mount,ubc,uio,vnode,vnode_if}.h; do
    mkdir -p "$OUT/files/${header%/*}"; echo '#include "FakeVnode.h"' > "$OUT/files/$header"
  done
  ${CXX:-g++} -std=c++20 "${flags[@]}" -Wno-missing-field-initializers -I "$OUT/files" -Itests -I. tests/kernel_file_test.cpp -o "$OUT/kernel_file" && "$OUT/kernel_file"
}
trace() {
  # 内核的头文件都换成 tests/fake/kernel.h
  local header
  for header in IOKit/IOLib.h IOKit/IOLocks.h pexpert/pexpert.h sys/errno.h sys/proc.h sys/proc_info.h sys/systm.h sys/sysctl.h libkern/sysctl.h kern/clock.h kern/thread.h; do
    mkdir -p "$OUT/include/${header%/*}"; echo '#include "kernel.h"' > "$OUT/include/$header"
  done
  ${CXX:-g++} -std=gnu++17 -O1 "${flags[@]}" -pthread -I "$OUT/include" -I tests/fake tests/syscall_trace_test.cpp SyscallTrace.cpp -o "$OUT/trace" && "$OUT/trace"
}
paths() {
  # 从补丁里取出函数的原文：shown.inc 是登记、换路径和自检，show.inc 是 gts7l_show
  sed -n '/^+static struct {/,/^ int$/s/^+//p' "../../patches/xnu/shown-file-paths.patch" > "$OUT/shown.inc"
  sed -n 's/^+//p' "../../patches/xnu/data-volume.patch" | awk '/^gts7l_show\(/ { print last; on = 1 } on { print } on && /^}/ { on = 0 } { last = $0 }' > "$OUT/show.inc"
  ${CC:-gcc} -std=gnu11 "${flags[@]}" -I "$OUT" tests/shown_paths_test.c -o "$OUT/paths" && "$OUT/paths"
}

# 互不相关，同时进行
jobs=()
calculation cpu_governor_test CpuGovernor.c & jobs+=($!)
calculation shutdown_test ShutdownLogic.c & jobs+=($!)
calculation last_record_test LastRecord.c & jobs+=($!)
files & jobs+=($!)
trace & jobs+=($!)
paths & jobs+=($!)
status=0; for job in "${jobs[@]}"; do wait "$job" || status=1; done
exit $status
