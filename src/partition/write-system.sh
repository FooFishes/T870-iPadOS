#!/usr/bin/env bash
# 把 make-disk.py 生成的系统盘里的四个 iPadOS 分区写进平板。平板在 TWRP，分区已经按 plan.py 建好。
#   write-system.sh [分区名…]      默认四个都写；例如只写 ipados-data 可以让 iPadOS 恢复成首次启动的状态
# 系统分区整个写入并校验；数据分区先丢弃全部内容，再写不为零的部分。
# 环境变量：SYSTEM 为 WSL 里的系统盘，其余见 src/remote/pad.sh
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
export MSYS_NO_PATHCONV=1
SYSTEM=${SYSTEM:-/home/$(wsl -d Ubuntu-26.04 -- whoami | tr -d '\r\n')/unixnu/boot/system.img}
CHUNK=131072   # 每段 512 MiB
linux() { wsl -d Ubuntu-26.04 -- "$@" 2> >(grep -av localhost >&2 || true); }
pad() { bash src/remote/pad.sh "$@"; }
[ $# -gt 0 ] || set -- ipados-os ipados-systemos ipados-hashes ipados-data

linux python3 - "$SYSTEM" <<'P' > t870/partition/system.txt
import struct, sys
with open(sys.argv[1], 'rb') as f:
    f.seek(8192)
    table = f.read(16384)
for i in range(0, 16384, 128):
    if table[i:i + 16] != bytes(16):
        first, last = struct.unpack_from('<QQ', table, i + 32)
        print(table[i + 56:i + 128].decode('utf-16-le').rstrip('\0'), first, last - first + 1)
P

# 平板上名为 $1 的分区。至少要有 $2 块，没有挂载，名称两处一致，而且只能是第 36 到 39 个分区
target() {
  pad shell <<T | tr -d '\r' | tail -1
p=\$(readlink -f /dev/block/by-name/$1); n=\${p##*/}
case \$p in /dev/block/sda3[6-9]) ;; *) echo 错误; exit ;; esac
grep -q "^PARTNAME=$1\$" /sys/class/block/\$n/uevent || { echo 错误; exit; }
grep -q "^\$p " /proc/mounts && { echo 错误; exit; }
[ \$((\$(cat /sys/class/block/\$n/size) / 8)) -ge $2 ] && echo \$p || echo 错误
T
}

for name in "$@"; do
  read -r _ first blocks < <(grep "^$name " t870/partition/system.txt) || { echo "系统盘里没有 $name"; exit 1; }
  device=$(target "$name" "$blocks")
  [[ $device = /dev/block/sda3[6-9] ]] || { echo "$name：平板上的分区不对，没有写入"; exit 1; }
  start=$SECONDS
  if [ "$name" != ipados-data ]; then
    # 分段传到平板的内存盘，核对后才写入。不用 adb exec-in：经过隧道时它会丢数据，却仍然返回成功
    chunk=t870/partition/chunk.bin
    for ((at = 0; at < blocks; at += CHUNK)); do
      count=$((blocks - at < CHUNK ? blocks - at : CHUNK))
      linux dd if="$SYSTEM" of="$chunk" bs=4096 skip=$((first + at)) count=$count status=none
      sum=$(sha256sum < "$chunk" | cut -d' ' -f1)
      pad push "$(cygpath -m "$chunk")" /tmp/chunk.bin < /dev/null > /dev/null
      result=$(pad shell <<T | tr -d '\r' | tail -1
[ "\$(sha256sum < /tmp/chunk.bin | cut -d' ' -f1)" = $sum ] || { echo 传输出错; exit; }
dd if=/tmp/chunk.bin of=$device bs=4096 seek=$at conv=notrunc,fsync 2>/tmp/dd.log && echo 已写入 || tail -1 /tmp/dd.log
rm -f /tmp/chunk.bin
T
      )
      [ "$result" = 已写入 ] || { echo "$name 第 $at 块：$result"; exit 1; }
      echo "$name：$(((at + count) * 100 / blocks))%，$((SECONDS - start)) 秒"
    done
    rm -f "$chunk"
    linux bash -c "dd if='$SYSTEM' bs=4096 skip=$first count=$blocks status=none | sha256sum | cut -d' ' -f1" > t870/partition/want.txt &
    got=$(pad shell "echo 3 > /proc/sys/vm/drop_caches; dd if=$device bs=4096 count=$blocks 2>/dev/null | sha256sum | cut -d' ' -f1" < /dev/null | tr -d '\r')
    wait $!
    [ "$got" = "$(tr -d '\r' < t870/partition/want.txt)" ] || { echo "$name：读回不一致"; exit 1; }
  else
    linux clang --target=aarch64-linux-gnu -nostdlib -static -ffreestanding -fuse-ld=lld -O2 src/partition/discard.c -o t870/partition/discard
    # 有内容的块合成一个文件，附上位置
    linux python3 - "$SYSTEM" "$first" "$blocks" t870/partition/data.bin t870/partition/data.sh "$device" <<'P'
import hashlib, os, sys
path, first, blocks, output, script, device = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), *sys.argv[4:]
runs, total = [], 0
with open(path, 'rb') as f, open(output, 'wb') as out:
    end, at = (first + blocks) * 4096, first * 4096
    while at < end:
        try:
            at = os.lseek(f.fileno(), at, os.SEEK_DATA)
        except OSError:
            break
        stop = min(os.lseek(f.fileno(), at, os.SEEK_HOLE), end)
        for block in range(at // 4096, -(-stop // 4096)):
            if block * 4096 >= end:
                break
            f.seek(block * 4096)
            data = f.read(4096)
            if any(data):
                if runs and runs[-1][0] + runs[-1][1] == block - first:
                    runs[-1][1] += 1
                else:
                    runs.append([block - first, 1])
                out.write(data)
                total += 1
        at = stop
digest = hashlib.sha256(open(output, 'rb').read()).hexdigest()
with open(script, 'w', newline='\n') as out:
    out.write('put() { dd if=/tmp/data.bin of=%s bs=4096 skip=$1 seek=$2 count=$3 conv=notrunc 2>/dev/null || exit 1; }\n' % device)
    out.write('get() { dd if=%s bs=4096 skip=$1 count=$2 2>/dev/null; }\n' % device)
    at = 0
    for start, count in runs:
        out.write(f'put {at} {start} {count}\n')
        at += count
    out.write('sync; echo 3 > /proc/sys/vm/drop_caches\n[ "$({\n' + ''.join(f'get {s} {c}\n' for s, c in runs) + f'}} | sha256sum | cut -d" " -f1)" = {digest} ] && echo 数据一致 || echo 数据不一致\n')
print(f'{total} 块有内容，分 {len(runs)} 段')
P
    for f in discard data.bin data.sh; do pad push "$(cygpath -m t870/partition/$f)" /tmp/$f < /dev/null | tail -1; done
    result=$(pad shell <<T | tr -d '\r'
chmod 755 /tmp/discard; /tmp/discard $device || { echo "丢弃失败 \$?"; exit; }
sync; echo 3 > /proc/sys/vm/drop_caches
# 丢弃后应当读出全零：检查开头 2 GiB，以及之后每 1 GiB 的开头 4 MiB
z() { [ "\$(dd if=$device bs=1048576 skip=\$1 count=\$2 2>/dev/null | tr -d '\\000' | head -c 1 | wc -c)" = 0 ]; }
z 0 2048 || { echo "丢弃后内容不为零"; exit; }
n=2048; while [ \$n -lt $((blocks / 256)) ]; do z \$n 4 || { echo "第 \$n MiB 不为零"; exit; }; n=\$((n + 1024)); done
echo 已清空
sh /tmp/data.sh; rm /tmp/data.bin /tmp/data.sh /tmp/discard
T
    )
    echo "$result"
    [[ $result = *已清空*数据一致 ]] || exit 1
  fi
  echo "$name -> $device：$blocks 块，已写入并校验，$((SECONDS - start)) 秒"
done
