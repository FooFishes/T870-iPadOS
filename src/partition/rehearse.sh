#!/usr/bin/env bash
# 在 Linux 上用稀疏文件模拟平板的磁盘，完整演练一遍分区改动。需要 root、f2fs-tools 和 clang。
#   rehearse.sh <gpt-primary.bin> <gpt-backup.bin>
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
work=$(mktemp -d /var/tmp/partition.XXXXXX) loop=
clean() { mountpoint -q "$work/data" && umount -R "$work/data"; [ -z "$loop" ] || losetup -d "$loop"; rm -rf "$work"; }
trap clean EXIT
# 刚写完时系统可能还在看这些分区，稍等再试
reread() { for _ in $(seq 20); do blockdev --rereadpt "$loop" 2> /dev/null && { sleep 1; return; }; sleep 0.5; done; fail "不能重新读分区表"; }
fail() { echo "失败：$*"; exit 1; }

last=$(python3 -c 'import struct,sys; print(struct.unpack_from("<Q", open(sys.argv[1],"rb").read(), 4096+32)[0])' "$1")
truncate -s $(((last + 1) * 4096)) "$work/disk"
loop=$(losetup -f --show -P -b 4096 "$work/disk")
dd if="$1" of="$loop" bs=4096 conv=notrunc,fsync status=none
dd if="$2" of="$loop" bs=4096 seek=$((last - 4)) conv=notrunc,fsync status=none
reread
user=${loop}p35
# 其他分区开头写入标记，最后确认没有被改动
for n in $(seq 34); do echo "partition $n" | dd of="${loop}p$n" bs=4096 conv=sync,fsync status=none; done
marks() { for n in $(seq 34); do head -c 4096 "${loop}p$n" | sha256sum; done | sha256sum; }
before=$(marks)
mkfs.f2fs -q -f "$user" > /dev/null
mkdir "$work/data" "$work/bind" "$work/plan"
mount -t f2fs "$user" "$work/data"
mkdir "$work/data/media"; mount --bind "$work/data/media" "$work/bind"
for n in $(seq 60); do head -c 8M /dev/urandom > "$work/data/media/$n"; done
for n in $(seq 1 2 60); do rm "$work/data/media/$n"; done
sync
files() { (cd "$work/data/media" && sha256sum * | sha256sum); }
content=$(files)

cd "$work/plan"
dd if="$loop" of=primary.before bs=4096 count=6 status=none
dd if="$loop" of=backup.before bs=4096 skip=$((last - 4)) count=5 status=none
dd if="$user" of=super.before bs=4096 count=2 status=none
make_plan() { python3 "$here/plan.py" --host "$@" "$work/plan" | tee /dev/stderr | sed -n 's/^方案在 //p'; }
other=$(make_plan --data-gib 99)
plan=$(make_plan)
cd "$plan"
step() { sh ./on-pad.sh "$plan" "$loop" "$user" "$work/data" "$1"; }

step table > /dev/null && fail "没有缩小就允许改分区表"
step check
cp primary.after keep; printf x >> primary.after; step check > /dev/null 2>&1 && fail "没有发现文件被改动"
cp "$other/primary.after" .; cp SHA256SUMS list; sha256sum primary.* backup.* super.before plan.env shrink layout on-pad.sh > SHA256SUMS
step check > /dev/null && fail "没有发现混进了另一套方案的分区表"
mv keep primary.after; mv list SHA256SUMS
step shrink
step shrink > /dev/null && fail "允许重复缩小"
mount -t f2fs "$user" "$work/data"
step table > /dev/null && fail "挂载时允许改分区表"
umount "$work/data"
# 只写了备份就断开的样子，再运行一次要能接着写完
dd if=backup.after of="$loop" bs=4096 seek=$((last - 4)) conv=notrunc,fsync status=none
table=$(step table) || fail "没有接着写完：$table"
[[ $table = *上次没有写完* ]] || fail "没有认出写到一半的分区表：$table"
# 模拟磁盘在写完以后自己重新读了分区表，相当于已经重启
table=$(step table) && fail "已经生效以后还能再做一次：$table"
[[ $table = *已经生效* ]] || fail "写完以后没有认出来：$table"
reread
sgdisk -v "$loop" | grep -q 'No problems found' || fail "sgdisk 认为分区表有问题"
fsck.f2fs --dry-run "$user" > fsck.txt 2>&1 || { tail -20 fsck.txt; fail "fsck 报告问题"; }
[ "$(marks)" = "$before" ] || fail "其他分区被改动"
# 写满新分区的开头和结尾，不能影响 userdata
for n in 36 37 38 39; do
  size=$(blockdev --getsize64 "${loop}p$n")
  head -c 64M /dev/urandom | dd of="${loop}p$n" bs=1M conv=fsync status=none
  head -c 64M /dev/urandom | dd of="${loop}p$n" bs=1M seek=$((size / 1048576 - 64)) conv=fsync status=none
done
mount -t f2fs "$user" "$work/data"
[ "$(files)" = "$content" ] || fail "文件内容变了"
head -c 256M /dev/urandom > "$work/data/new"; sync
umount -R "$work/bind" 2> /dev/null || true
umount "$work/data"
fsck.f2fs --dry-run "$user" > fsck.txt 2>&1 || { tail -20 fsck.txt; fail "写入新文件后 fsck 报告问题"; }
echo "演练通过：文件内容一致，其他 34 个分区没有变化，fsck 和 sgdisk 都没有发现问题"
