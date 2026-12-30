#!/usr/bin/env bash
# on-pad.sh 的测试，由 run.sh 运行。磁盘是普通文件；挂载、fsck、sysfs 和内核的缩小都换成假的，不需要 root。
# 每个停下的场景都要求磁盘一个字节也没有变。几种 shell、几组场景同时运行。用法：on_pad_test.sh [on-pad.sh 的路径]
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
script=$(realpath "${1:-$here/../on-pad.sh}")
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
total=0 failed=0
base=$work/base; mkdir -p "$base"/{bin,data,dev,proc,devices/sda/sda3/holders,class}

# 磁盘、方案和平板的样子只做一次，每个场景复制一份。userdata 已经缩小并卸载
python3 -B "$here/pad_fixture.py" "$base"
mv "$base/disk" "$base/dev/sda"; mv "$base/user" "$base/dev/sda3"
clang -nostdlib -static -ffreestanding -fuse-ld=lld -O2 -Wall -Wextra -Werror "$here/../layout.c" -o "$base/plan/layout"
ln -s sda3 "$base/dev/userdata"
ln -s ../devices/sda/sda3 "$base/class/sda3"
echo $((512 * 8)) > "$base/devices/sda/sda3/start"; echo 8:3 > "$base/devices/sda/sda3/dev"
echo "tmpfs /tmp tmpfs rw 0 0" > "$base/proc/mounts"
echo "20 1 0:18 / /tmp rw shared:2 - tmpfs tmpfs rw" > "$base/proc/mountinfo"
printf 'Info: checkpoint state = 45 :  crc compacted_summary unmount\n[FSCK] Unreachable nat entries                        [Ok..] [0x0]\n[FSCK] fixing SIT types\n[FSCK] other corrupted bugs                           [Ok..]\n\nDone: 1.0 secs\n' > "$base/fsck.out"
# 假的缩小：把两份超级块里的块数改成 595。假的命令都在场景的目录里运行
cat > "$base/plan/shrink" <<'D'
#!/bin/bash
[ "$2" = 512 ] || exit 22
for at in 1060 5156; do printf '\x53\x02' | /usr/bin/dd of=../dev/sda3 bs=1 seek=$at conv=notrunc status=none; done
D
# BAD_SUPER 让某一份超级块读失败，SHORT_SUPER 只给 4 个零字节。BAD_WRITE 是 backup 或 primary：写那一份时只写进前两块就出错
cat > "$base/bin/dd" <<'D'
#!/bin/bash
for a in "$@"; do case $a in if=*) in=${a#if=} ;; skip=*) skip=${a#skip=} ;; seek=*) seek=${a#seek=} ;; of=*) out=${a#of=} ;; esac; done
if [[ ${in:-} = */dev/sda3 || ${in:-} = */dev/userdata ]]; then
  if [ "$skip" = "${BAD_SUPER:-}" ]; then echo "I/O error" >&2; exit 1; fi
  if [ "$skip" = "${SHORT_SUPER:-}" ]; then printf '\0\0\0\0' > "${out:-/dev/stdout}"; exit 0; fi
fi
if [[ ${out:-} = */dev/sda ]]; then
  if [ -n "${seek:-}" ]; then part=backup; else part=primary; fi
  if [ "$part" = "${BAD_WRITE:-}" ]; then /usr/bin/dd "$@" count=2; exit 1; fi
fi
exec /usr/bin/dd "$@"
D
printf '#!/bin/bash\nstat -L -c %%s "$2"\n' > "$base/bin/blockdev"
printf '#!/bin/bash\ncat ../fsck.out; exit ${FSCK:-0}\n' > "$base/bin/fsck.f2fs"
printf '#!/bin/bash\nexit ${MOUNT:-0}\n' > "$base/bin/mount"
# 卸载时去掉挂载表里的那一行（两种挂载表的目录都在一对空格中间）
printf '#!/bin/bash\nfor f in ../proc/mount*; do grep -v " $1 " "$f" > ../m; cat ../m > "$f"; done\n' > "$base/bin/umount"
printf '#!/bin/bash\necho "F2FS-fs (sda35): Wrong journal entry on segno 66546"\n' > "$base/bin/dmesg"
printf '#!/bin/bash\n:\n' > "$base/bin/sync"
# 可用空间由 FREE 决定，不受电脑上临时目录大小的影响
printf '#!/bin/bash\n[ "$3" = %%a ] && { echo "${FREE:-3000000}"; exit; }\nexec /usr/bin/stat "$@"\n' > "$base/bin/stat"
chmod +x "$base"/bin/* "$base/plan/shrink"

prepare() { # 缩小完成、已经卸载的样子
  cd "$work"; rm -rf "$pad"; cp -r "$base" "$pad"; cd "$pad"
  sed -e "s#/proc/sys/vm/drop_caches#$pad/proc/drop#" -e "s#/proc/mounts#$pad/proc/mounts#g" -e "s#/proc/self/mountinfo#$pad/proc/mountinfo#g" -e "s#/sys/class/block#$pad/class#g" "$script" > plan/on-pad.sh
  relist
}
relist() { (cd plan && sha256sum primary.* backup.* super.before plan.env shrink layout on-pad.sh > SHA256SUMS); }   # 重新生成清单，文件校验因此总能通过
blocks() { local at; for at in 1060 5156; do printf "\\x$(printf %02x $(($1 & 255)))\\x$(printf %02x $(($1 >> 8)))" | dd of=dev/sda3 bs=1 seek=$at conv=notrunc status=none; done; }
mount_at() { # $1 来源 $2 目录 $3 设备号 $4 选项。两种挂载表都写
  echo "$1 $2 f2fs $4,lazytime 0 0" >> proc/mounts
  echo "30 1 $3 / $2 $4,nosuid - f2fs $1 $4,lazytime" >> proc/mountinfo
}
mounted() { # 缩小之前的样子：$1 超级块里的块数 $2 挂载的来源 $3 设备号 $4 选项
  prepare; blocks "$1"; mount_at "$2" "$pad/data" "$3" "${4:-rw}"
}
disk_has() { cmp -s <(head -c $((6 * 4096)) dev/sda) "plan/primary.$1" && cmp -s <(tail -c $((5 * 4096)) dev/sda) "plan/backup.$2"; }   # 磁盘上的主表和备表各是哪一份
put() { # 模拟上次写到一半：$1 primary 或 backup $2 来自哪个文件 $3 写了几块
  local at=0; [ "$1" = primary ] || at=4695
  dd if="$2" of=dev/sda bs=4096 seek=$at count="$3" conv=notrunc status=none
}
step() { PATH=$pad/bin:$PATH $shell plan/on-pad.sh "$pad/plan" "$pad/dev/sda" "${USER_NODE:-$pad/dev/sda3}" "$pad/data" "$1" > out.txt 2>&1; }
report() { total=$((total + 1)); if [ "$2" != 0 ]; then failed=$((failed + 1)); echo "失败（$shell）：$1"; sed 's/^/    /' out.txt; fi; }
passes() { local r=0; step table || r=1; disk_has after after || r=1; report "$1" $r; }
try() { # $1 步骤 $2 应当成功（0）还是停下（1）$3 说明。磁盘都不能变
  local r=0
  cp dev/sda keep; step "$1" || r=1
  [ $r = 0 ] || grep -q '^停止：' out.txt || r=3
  cmp -s dev/sda keep || r=2
  [ $r = "$2" ]; report "$3" $?
}
stops() { try table 1 "$1"; }
says() { local r=0; grep -q "$1" "${2:-out.txt}" || r=1; report "说明里有：$1" $r; }

# 挂载表里认不出的行：不知道是什么，就不能当成没有挂载。后面是少见但有效的
unknown=("garbage" "30 1 / /data rw - f2fs x rw" "30 1 8:3 / /data rw,nosuid" "30 1 8:x / /data rw - f2fs x rw" "30 1  8:3 / /data rw - f2fs x rw" "30 1 8:3 / data rw - f2fs x rw")
unusual=("31 20 0:4 net:[4026532008] /run/netns/a rw shared:3 master:1 - nsfs nsfs rw" "32 20 0:30 / /mnt/with\\040space ro - tmpfs  rw,size=4k" "33 20 8:4 /sub /mnt/b ro,noatime - ext4 /dev/root rw")

test_table() { # 缩小以后写分区表
  local line
  prepare; passes "两份超级块一致时写入两份分区表"
  prepare; BAD_SUPER=0 stops "第一份超级块读失败"
  prepare; BAD_SUPER=1 stops "第二份超级块读失败"
  prepare; SHORT_SUPER=1 stops "第二份超级块只读到 4 字节"
  prepare; printf '\1' | dd of=dev/sda3 bs=1 seek=$((4096 + 1024 + 100)) conv=notrunc status=none; stops "两份超级块内容不同"
  prepare; blocks 4179; stops "文件系统还没有缩小"
  prepare; blocks 596; stops "文件系统多一块"
  prepare; mount_at "$pad/dev/sda3" /data 8:3 rw; stops "userdata 还挂载着"
  prepare; mount_at "$pad/dev/userdata" /data 8:3 rw; stops "以 by-name 链接挂载着"
  prepare; mount_at /dev/root /data 8:3 ro; stops "以认不出的名字挂载着"
  prepare; rm proc/mounts proc/mountinfo; stops "读不出挂载表"
  prepare; : > proc/mounts; : > proc/mountinfo; stops "挂载表是空的"
  for line in "${unknown[@]}"; do prepare; echo "$line" >> proc/mountinfo; stops "挂载表里有认不出的一行：$line"; done
  prepare; printf '%s\n' "${unusual[@]}" >> proc/mountinfo; passes "少见但有效的挂载表"
  prepare; echo garbage > devices/sda/sda3/dev; stops "设备号认不出"
  prepare; rmdir devices/sda/sda3/holders; stops "读不出映射设备"
  prepare; mkdir devices/sda/sda3/holders/dm-0; stops "上面还有映射设备"
  prepare; echo 4104 > devices/sda/sda3/start; stops "分区的起点不同"
  prepare; mkdir -p devices/sdb; mv devices/sda/sda3 devices/sdb/; ln -sfn ../devices/sdb/sda3 class/sda3; stops "分区在别的磁盘上"
  prepare; sed -i '1a\	Error: build_sit_entries: segno(66546) is invalid!!!' fsck.out; stops "fsck 返回 0，但提示段号无效"
  prepare; sed -i '/^Done/d' fsck.out; stops "fsck 没有运行完"
  prepare; FSCK=1 stops "fsck 报告错误"
  prepare; rm bin/fsck.f2fs; PATH=$(echo "$PATH" | tr ':' '\n' | grep -v sbin | paste -sd:) stops "没有 fsck.f2fs"
  prepare; MOUNT=32 stops "缩小后不能挂载"; says "Wrong journal" plan/dmesg.txt
  prepare; USER_NODE=$pad/dev/userdata passes "用 by-name 链接指定 userdata"
  prepare; echo x >> plan/primary.after; stops "方案文件被改动"
  prepare; sed -i '/plan.env/d' plan/SHA256SUMS; stops "清单里少一个文件"
}

test_mixed() { # 两套方案混在一起，或者差一块。清单都重新生成过，只有解析分区表才看得出来
  local what variable step bad
  for what in primary.after backup.after plan.env "primary.after backup.after" "primary.after plan.env"; do
    prepare; for f in $what; do cp "other/$f" plan/; done; relist; stops "来自另一套方案：$what"
    mounted 4179 "$pad/dev/sda3" 8:3; for f in $what; do cp "other/$f" plan/; done; relist; try check 1 "检查：来自另一套方案：$what"
    try shrink 1 "缩小：来自另一套方案：$what"
  done
  for variable in DISK_BYTES BACKUP_AT USER_AT USER_BYTES LIMIT FILESYSTEM REQUEST EXPECTED; do
    for step in 1 -1; do
      prepare; sed -i "s/^$variable=.*/$variable=$(($(sed -n "s/^$variable=//p" plan/plan.env) + step))/" plan/plan.env; relist; stops "$variable 差 $step"
    done
  done
  for bad in "$base"/bad-*; do
    prepare; cp "$bad"/* plan/; relist; stops "分区表：${bad##*/bad-}"
    mounted 4179 "$pad/dev/sda3" 8:3; cp "$bad"/* plan/; relist; try shrink 1 "缩小：${bad##*/bad-}"
  done
  prepare; printf x | dd of=plan/backup.after bs=1 seek=$((4 * 4096 + 60)) conv=notrunc status=none; relist; stops "备份的表头校验和不对"
}

test_interrupted() { # 上次写到一半
  prepare; put backup plan/backup.after 5; passes "备份写完、主表没有写，接着写完"; says "上次没有写完"
  prepare; put backup plan/backup.after 2; passes "备份写了两块"
  prepare; put backup plan/backup.after 5; put primary plan/primary.after 3; passes "主表写了三块"
  prepare; put backup plan/backup.after 5; FSCK=1 stops "接着写之前同样要检查文件系统"
  # 两份表都写好以后，成功还要文件系统也核对过；没有通过时说清楚是哪一部分
  local written="put backup plan/backup.after 5; put primary plan/primary.after 6"
  prepare; eval "$written"; try table 0 "两份都已经写好"; says "^分区表：.*没有写入"; says "^文件系统：.*通过"
  prepare; eval "$written"; blocks 596; try table 1 "两份都已经写好，文件系统大一块"; says "^分区表：.*没有写入"; says "^文件系统：没有通过"
  prepare; eval "$written"; FSCK=1 try table 1 "两份都已经写好，fsck 报告错误"; says "^文件系统：没有通过"
  prepare; eval "$written"; mount_at x /data 8:3 rw; try table 1 "两份都已经写好，userdata 又挂载了"; says "^文件系统：没有通过"
  prepare; eval "$written"; truncate -s $(($(stat -c %s dev/sda3) - 4096)) dev/sda3; try table 1 "已经生效，userdata 是新的大小"; says "已经生效"; says "文件系统这次没有检查"
  prepare; truncate -s $(($(stat -c %s dev/sda3) - 4096)) dev/sda3; stops "userdata 不是制定方案时的大小"; says "大小不对"
  prepare; put backup other/backup.after 5; stops "备份是另一套方案的"
  prepare; put primary plan/primary.after 6; stops "主表是新的，备份却是原来的"
  prepare; printf x | dd of=dev/sda bs=4096 seek=4 conv=notrunc status=none; stops "主表有别的改动"
  prepare; put backup plan/backup.after 5; printf x | dd of=dev/sda bs=4096 seek=4697 conv=notrunc status=none; stops "备份有别的改动"
  prepare; BAD_WRITE=backup step table; r=$?; [ $r != 0 ] && cmp -s <(head -c $((6 * 4096)) dev/sda) plan/primary.before; report "写备份出错时不动主表" $?
  says '^停止：'; passes "写备份出错以后重新运行"
  prepare; BAD_WRITE=primary step table; [ $? != 0 ] && cmp -s <(tail -c $((5 * 4096)) dev/sda) plan/backup.after; report "写主表出错" $?
  says "不要重启"; passes "写主表出错以后重新运行"
}

test_shrink() { # 缩小之前，userdata 自己以可写的 F2FS 挂载在那个目录。可以直接运行 shrink，所以两步的检查一样
  local step
  for step in check shrink; do
    mounted 4179 "$pad/dev/userdata" 8:3; try $step 0 "$step：通过"
    mounted 4179 "$pad/dev/userdata" 8:3; FREE=2100820 try $step 0 "$step：可用空间刚好够"
    mounted 4179 "$pad/dev/userdata" 8:3; FREE=2100819 try $step 1 "$step：可用空间差一块"
    mounted 4000 "$pad/dev/sda3" 8:3; try $step 1 "$step：大小与方案不同"
    mounted 4180 "$pad/dev/sda3" 8:3; try $step 1 "$step：大小差一块"
    mounted 4179 /dev/other 8:4; try $step 1 "$step：挂载的是别的设备"
    mounted 4179 "$pad/dev/sda3" 8:3 ro; try $step 1 "$step：只读挂载"
    mounted 4179 "$pad/dev/sda3" 8:3; mount_at tmpfs "$pad/data" 0:18 rw; try $step 1 "$step：上面又挂载了别的"
    mounted 4179 "$pad/dev/sda3" 8:3; rm proc/mounts proc/mountinfo; try $step 1 "$step：读不出挂载表"
    mounted 4179 "$pad/dev/sda3" 8:3; echo garbage >> proc/mountinfo; try $step 1 "$step：挂载表里有认不出的一行"
    mounted 4179 "$pad/dev/sda3" 8:3; BAD_SUPER=1 try $step 1 "$step：一份超级块读失败"
    mounted 4179 "$pad/dev/sda3" 8:3; put backup plan/backup.after 5; try $step 1 "$step：备份已经换成新的"
  done
  mounted 4179 "$pad/dev/sda3" 8:3; mount_at "$pad/dev/userdata" "$pad/data/media" 8:3 rw
  try shrink 0 "缩小并卸载"; ! grep -q f2fs proc/mountinfo; report "缩小后全部卸载" $?
  passes "缩小以后写分区表"
  mounted 4179 "$pad/dev/sda3" 8:3; printf '#!/bin/sh\nexit 28\n' > plan/shrink; relist; try shrink 1 "内核拒绝缩小"
}

shells=(sh bash); command -v busybox > /dev/null && shells+=("busybox sh"); command -v mksh > /dev/null && shells+=(mksh)
running=0
for shell in "${shells[@]}"; do
  for group in test_table test_mixed test_interrupted test_shrink; do
    running=$((running + 1)) pad=$work/pad$running
    { set +e; $group; echo "$total $failed" > "$work/count$running"; } > "$work/report$running" 2>&1 &
    [ $((running % 6)) != 0 ] || wait -n
  done
done
wait
for i in $(seq $running); do
  cat "$work/report$i"
  read -r one bad < "$work/count$i"; total=$((total + one)) failed=$((failed + bad))
done
echo "on-pad.sh：$total 个场景（${#shells[@]} 种 shell），$failed 个失败"
[ "$failed" = 0 ] && [ "$total" -gt 0 ]
