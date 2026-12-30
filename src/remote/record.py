#!/usr/bin/env python3
"""取回内核重启前的最后记录（Gts7lPlatform/LastLog.cpp）。平板要在 TWRP 里，只读 ipados-hashes 分区末尾的 64 块。

  record.py 输出文件

开头是 “restart type …” 时，后面是 panic 信息和控制台日志；“no record” 表示没有经过内核就停了，也就是硬件复位或断电。
更早的一条还没有存成普通文件时，区域里有两条（Gts7lPlatform/LastRecord.h），新的在后一半，这里把它放到前面。
日志里可能有设备信息，只留在本机。
"""
import base64
import gzip
import hashlib
import pathlib
import sys

import shots

BLOCK, COUNT = 4096, 64   # 与 Gts7lUfs.cpp 的 recordBlocks 相同。分区的最后一块留给启动菜单

SCRIPT = f'''P=/dev/block/by-name/ipados-hashes; [ -e $P ] || P=/dev/block/bootdevice/by-name/ipados-hashes
S=$(blockdev --getsize64 $P) && F=$((S / {BLOCK} - {COUNT + 1})) && [ $F -gt 0 ] &&
echo "sum $(dd if=$P bs={BLOCK} skip=$F count={COUNT} 2>/dev/null | sha256sum | cut -d' ' -f1)" &&
dd if=$P bs={BLOCK} skip=$F count={COUNT} 2>/dev/null | gzip -1 | base64 && echo end
'''


def read():
    for _ in range(3):   # 远程连接偶尔会断
        lines = shots.pad('shell', input=SCRIPT.encode()).stdout.decode(errors='replace').replace('\r', '').split('\n')
        try:
            start, end = next(i for i, line in enumerate(lines) if line.startswith('sum ')), lines.index('end')
            data = gzip.decompress(base64.b64decode(''.join(lines[start + 1:end])))
        except (StopIteration, ValueError, OSError, EOFError):
            continue
        if len(data) == BLOCK * COUNT and hashlib.sha256(data).hexdigest() == lines[start][4:]:
            return data
    sys.exit('没有取到记录')


def arrange(data):
    half = len(data) // 2
    older, newer = data[:half].rstrip(b'\n'), data[half:].rstrip(b'\n')
    if newer.startswith(b'later restart type '):
        return newer.removeprefix(b'later ') + b'\n---- earlier record, not saved to a file yet\n' + older + b'\n'
    if older.startswith(b'restart type ') and newer.startswith(b'no record, boot '):   # 这次开机没有留下记录
        return newer + b'\n---- earlier record, not saved to a file yet\n' + older + b'\n'
    return data.rstrip(b'\n') + b'\n'


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    text = arrange(read())
    pathlib.Path(sys.argv[1]).write_bytes(text)
    print(text.split(b'\n', 1)[0][:200].decode(errors='replace'))
