#!/usr/bin/env bash
# 在电脑上检查调频、关机期限、重启记录的排列和在内核里写文件
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
for pair in cpu_governor_test:CpuGovernor.c shutdown_test:ShutdownLogic.c last_record_test:LastRecord.c; do
  ${CC:-gcc} -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Werror -fsanitize=address,undefined -I. "tests/${pair%:*}.c" "${pair#*:}" -o "$OUT/test" && "$OUT/test" | tail -1
done
# KernelFile.cpp 包含的内核头文件都换成替身
mkdir -p "$OUT/fake/IOKit" "$OUT/fake/sys"
for header in IOKit/IOLib.h sys/{fcntl,mount,ubc,uio,vnode,vnode_if}.h; do echo '#include "FakeVnode.h"' >"$OUT/fake/$header"; done
${CXX:-g++} -std=c++20 -Wall -Wextra -Werror -Wno-missing-field-initializers -fsanitize=address,undefined -I"$OUT/fake" -Itests -I. tests/kernel_file_test.cpp -o "$OUT/test" && "$OUT/test" | tail -5
