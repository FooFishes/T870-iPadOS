#!/usr/bin/env bash
# on-pad.sh 的测试，由 run.sh 运行。磁盘是普通文件；挂载、fsck、sysfs 和内核的缩小都换成假的，不需要 root。
# 每个失败的场景都要求磁盘一个字节也没有变。用法：on_pad_test.sh [on-pad.sh 的路径]
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
script=${1:-$here/../on-pad.sh}
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
total=0 failed=0 shell=sh

prepare() { # 缩小完成、已经卸载的样子
  rm -rf "$work/pad"; mkdir -p "$work"/pad/{plan,bin,data,dev,proc,devices/sda/sda3/holders,class}
  cd "$work/pad"
  # 磁盘 2000 块，userdata 从第 100 块起占 1800 块，缩小后 1000 块
  head -c $((2000 * 4096)) /dev/zero > dev/sda
  for n in primary.before primary.after; do head -c $((6 * 4096)) /dev/urandom > "plan/$n"; done
  for n in backup.before backup.after; do head -c $((5 * 4096)) /dev/urandom > "plan/$n"; done
  dd if=plan/primary.before of=dev/sda conv=notrunc status=none
  dd if=plan/backup.before of=dev/sda bs=4096 seek=1995 conv=notrunc status=none
  python3 - dev/sda3 <<'P'
import struct, sys
body = bytearray(b'\x5a' * 3072)
struct.pack_into('<Q', body, 36, 1000)
open(sys.argv[1], 'wb').write((bytes(1024) + body) * 2 + bytes(1798 * 4096))
P
  ln -s sda3 dev/userdata
  ln -s ../devices/sda/sda3 class/sda3
  echo $((100 * 8)) > devices/sda/sda3/start; echo 8:3 > devices/sda/sda3/dev
  printf 'DISK_BYTES=%s\nBACKUP_AT=1995\nUSER_AT=100\nUSER_BYTES=%s\nLIMIT=1100\nFILESYSTEM=1800\nREQUEST=1000\nEXPECTED=1000\n' $((2000 * 4096)) $((1800 * 4096)) > plan/plan.env
  echo "tmpfs /tmp tmpfs rw 0 0" > proc/mounts
  echo "20 1 0:18 / /tmp rw shared:2 - tmpfs tmpfs rw" > proc/mountinfo
  printf 'Info: checkpoint state = 45 :  crc compacted_summary unmount\n[FSCK] Unreachable nat entries                        [Ok..] [0x0]\n[FSCK] fixing SIT types\n[FSCK] other corrupted bugs                           [Ok..]\n\nDone: 1.0 secs\n' > fsck.out
  # 假的命令。BAD_SUPER 让某一份超级块读失败，SHORT_SUPER 只给 4 个零字节
  cat > bin/dd <<D
#!/bin/bash
for a in "\$@"; do case \$a in if=*) in=\${a#if=} ;; skip=*) skip=\${a#skip=} ;; of=*) out=\${a#of=} ;; esac; done
if [[ \${in:-} = */dev/sda3 || \${in:-} = */dev/userdata ]]; then
  if [ "\$skip" = "\${BAD_SUPER:-}" ] || { [ -n "\${BAD_SUPER:-}" ] && [ \$((BAD_SUPER * 1024 + 256 + 9)) = "\$skip" ]; }; then echo "I/O error" >&2; exit 1; fi
  if [ "\$skip" = "\${SHORT_SUPER:-}" ]; then printf '\0\0\0\0' > "\${out:-/dev/stdout}"; exit 0; fi
fi
if [ -n "\${BAD_WRITE:-}" ] && [[ \${out:-} = */dev/sda ]]; then exit 1; fi
exec /usr/bin/dd "\$@"
D
  printf '#!/bin/bash\nstat -L -c %%s "$2"\n' > bin/blockdev
  printf '#!/bin/bash\ncat "%s/fsck.out"; exit ${FSCK:-0}\n' "$PWD" > bin/fsck.f2fs
  printf '#!/bin/bash\necho mount >> "%s/calls"; exit ${MOUNT:-0}\n' "$PWD" > bin/mount
  printf '#!/bin/bash\necho umount >> "%s/calls"\n' "$PWD" > bin/umount
  printf '#!/bin/bash\necho "F2FS-fs (sda35): Wrong journal entry on segno 66546"\n' > bin/dmesg
  printf '#!/bin/bash\n:\n' > bin/sync
  # 可用空间由 FREE 决定，不受电脑上临时目录大小的影响
  printf '#!/bin/bash\n[ "$3" = %%a ] && { echo "${FREE:-3000000}"; exit; }\nexec /usr/bin/stat "$@"\n' > bin/stat
  chmod +x bin/*
  sed -e "s#/proc/sys/vm/drop_caches#$PWD/proc/drop#" -e "s#/proc/mounts#$PWD/proc/mounts#g" -e "s#/proc/self/mountinfo#$PWD/proc/mountinfo#g" -e "s#/sys/class/block#$PWD/class#g" "$script" > plan/on-pad.sh
  (cd plan && sha256sum primary.* backup.* plan.env on-pad.sh > SHA256SUMS)
  before=$(sha256sum < dev/sda)
}
mount_at() { # $1 来源 $2 目录 $3 设备号 $4 选项。两种挂载表都写
  echo "$1 $2 f2fs $4,lazytime 0 0" >> proc/mounts
  echo "30 1 $3 / $2 $4,nosuid - f2fs $1 $4,lazytime" >> proc/mountinfo
}
step() { PATH=$work/pad/bin:$PATH $shell plan/on-pad.sh "$PWD/plan" "$PWD/dev/sda" "${USER_NODE:-$PWD/dev/sda3}" "$PWD/data" "$1" > out.txt 2>&1; }
report() { total=$((total + 1)); if [ "$2" != 0 ]; then failed=$((failed + 1)); echo "失败（$shell）：$1"; sed 's/^/    /' out.txt; fi; }
passes() { local r=0; step table || r=1; cmp -s <(head -c $((6 * 4096)) dev/sda) plan/primary.after && cmp -s <(tail -c $((5 * 4096)) dev/sda) plan/backup.after || r=1; report "$1" $r; }
stops() { local r=0; step table && r=1; [ "$(sha256sum < dev/sda)" = "$before" ] || r=1; report "$1" $r; }

shells=(sh bash); command -v busybox > /dev/null && shells+=("busybox sh"); command -v mksh > /dev/null && shells+=(mksh)
for shell in "${shells[@]}"; do
  prepare; passes "两份超级块一致时写入两份分区表"
  prepare; BAD_SUPER=0 stops "第一份超级块读失败"
  prepare; BAD_SUPER=1 stops "第二份超级块读失败"
  prepare; SHORT_SUPER=1 stops "第二份超级块只读到 4 字节"
  prepare; printf '\1' | dd of=dev/sda3 bs=1 seek=$((4096 + 1024 + 100)) conv=notrunc status=none; stops "两份超级块内容不同"
  prepare; for at in 1060 5156; do printf '\xd0\x07' | dd of=dev/sda3 bs=1 seek=$at conv=notrunc status=none; done; stops "文件系统还没有缩小"
  prepare; mount_at "$PWD/dev/sda3" /data 8:3 rw; stops "userdata 还挂载着"
  prepare; mount_at "$PWD/dev/userdata" /data 8:3 rw; stops "以 by-name 链接挂载着"
  prepare; mount_at /dev/root /data 8:3 ro; stops "以认不出的名字挂载着"
  prepare; rm proc/mounts proc/mountinfo; stops "读不出挂载表"
  prepare; : > proc/mounts; : > proc/mountinfo; stops "挂载表是空的"
  prepare; rmdir devices/sda/sda3/holders; stops "读不出映射设备"
  prepare; mkdir devices/sda/sda3/holders/dm-0; stops "上面还有映射设备"
  prepare; echo 808 > devices/sda/sda3/start; stops "分区的起点不同"
  prepare; mkdir -p devices/sdb; mv devices/sda/sda3 devices/sdb/; ln -sfn ../devices/sdb/sda3 class/sda3; stops "分区在别的磁盘上"
  prepare; sed -i '1a\	Error: build_sit_entries: segno(66546) is invalid!!!' fsck.out; stops "fsck 返回 0，但提示段号无效"
  prepare; sed -i '/^Done/d' fsck.out; stops "fsck 没有运行完"
  prepare; FSCK=1 stops "fsck 报告错误"
  prepare; rm bin/fsck.f2fs; PATH=$(echo "$PATH" | tr ':' '\n' | grep -v sbin | paste -sd:) stops "没有 fsck.f2fs"
  prepare; MOUNT=32 stops "缩小后不能挂载"; grep -q "Wrong journal" plan/dmesg.txt || { echo "失败：没有留下内核的说明"; failed=$((failed + 1)); }
  prepare; BAD_WRITE=1 stops "写入失败"; grep -q '^停止：' out.txt || { echo "失败：写入失败时没有说明"; failed=$((failed + 1)); }
  prepare; USER_NODE=$PWD/dev/userdata passes "用 by-name 链接指定 userdata"
  prepare; echo x >> plan/primary.after; stops "方案文件被改动"

  # 缩小之前：检查和缩小都要求 userdata 自己以可写的 F2FS 挂载在那个目录
  mounted() { # $1 超级块里的块数 $2 挂载的来源 $3 设备号 $4 选项
    prepare; python3 -c 'import struct,sys; f=open(sys.argv[1],"r+b"); [(f.seek(at), f.write(struct.pack("<Q", int(sys.argv[2])))) for at in (1060, 5156)]' dev/sda3 "$1"
    mount_at "$2" "$PWD/data" "$3" "${4:-rw}"
    # 假的缩小：把两份超级块改成 1000 块。卸载时去掉挂载表里的那一行（两种挂载表的目录都在一对空格中间）
    printf '#!/bin/bash\n[ "$2" = 1000 ] && python3 -c '"'"'import struct; f=open("%s/dev/sda3","r+b"); [(f.seek(at), f.write(struct.pack("<Q", 1000))) for at in (1060, 5156)]'"'"'\n' "$PWD" > plan/shrink
    printf '#!/bin/bash\nfor f in "%s"/proc/mount*; do grep -v " $1 " "$f" > m; cat m > "$f"; done\n' "$PWD" > bin/umount
    chmod +x plan/shrink bin/umount
  }
  try() { local r=0; step "$1" || r=1; [ "$(sha256sum < dev/sda)" = "$before" ] || r=2; if [ $r = "$2" ]; then r=0; else r=1; fi; report "$3" $r; }
  for step in check shrink; do   # 可以直接运行 shrink，所以两步的检查一样
    mounted 1800 "$PWD/dev/userdata" 8:3; try $step 0 "$step：通过"
    mounted 1800 "$PWD/dev/userdata" 8:3; FREE=2097953 try $step 0 "$step：可用空间刚好够"
    mounted 1800 "$PWD/dev/userdata" 8:3; FREE=2097952 try $step 1 "$step：可用空间差一块"
    mounted 1700 "$PWD/dev/sda3" 8:3; try $step 1 "$step：大小与方案不同"
    mounted 1801 "$PWD/dev/sda3" 8:3; try $step 1 "$step：大小差一块"
    mounted 1800 /dev/other 8:4; try $step 1 "$step：挂载的是别的设备"
    mounted 1800 "$PWD/dev/sda3" 8:3 ro; try $step 1 "$step：只读挂载"
    mounted 1800 "$PWD/dev/sda3" 8:3; mount_at tmpfs "$PWD/data" 0:18 rw; try $step 1 "$step：上面又挂载了别的"
    mounted 1800 "$PWD/dev/sda3" 8:3; rm proc/mounts proc/mountinfo; try $step 1 "$step：读不出挂载表"
    mounted 1800 "$PWD/dev/sda3" 8:3; BAD_SUPER=1 try $step 1 "$step：一份超级块读失败"
  done
  mounted 1800 "$PWD/dev/sda3" 8:3; mount_at "$PWD/dev/userdata" "$PWD/data/media" 8:3 rw
  try shrink 0 "缩小并卸载"; grep -q f2fs proc/mountinfo && { echo "失败：没有全部卸载"; failed=$((failed + 1)); }
  mounted 1800 "$PWD/dev/sda3" 8:3; printf '#!/bin/sh\nexit 28\n' > plan/shrink; try shrink 1 "内核拒绝缩小"
done
echo "on-pad.sh：$total 个场景（${#shells[@]} 种 shell），$failed 个失败"
[ "$failed" = 0 ]
