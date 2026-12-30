#!/usr/bin/env python3
"""从平板读出的两份分区表和 F2FS 超级块，算出新的分区表。只在电脑上读写文件，不接触平板。在 WSL 里运行，需要 clang。

  plan.py <目录> [--data-gib 100] [--host]
目录里需要 primary.before（开头 6 块）、backup.before（末尾 5 块）、super.before（userdata 开头 2 块）。
每次都新建一个 <目录>/plan-<编号>，里面是 on-pad.sh 需要的全部文件和清单，把它整个推送到平板。两次的方案放在不同的目录里，
不会混在一起；全部写好并核对以后目录才会出现，中途失败时什么都不留下，以前的方案也不变。
--host 把里面的程序编译成给电脑用的，只用来演练（rehearse.sh）。

userdata 从末尾缩小，腾出的位置依次放 ipados-os、ipados-systemos、ipados-hashes、ipados-data。
除了 userdata 的结尾和四个新增的项，分区表的其他内容必须一字节不差。
"""
import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from pathlib import Path

BLOCK, SEGMENT = 4096, 512          # F2FS 的段是 512 块，新分区也按它对齐
APFS = uuid.UUID('7C3457EF-0000-11AA-AA11-00306543ECAC')
HASHES = uuid.UUID('5B0F2D0A-6F0E-4C57-9E0B-6774376C6873')
# ipados-hashes 的校验数据后面要留出的块：64 块重启记录（Gts7lUfs.cpp 的 prepareRecord），最后一块是启动菜单的默认项
TAIL = 65
SYSTEM = [('ipados-os', APFS, 1483776), ('ipados-systemos', APFS, 806400), ('ipados-hashes', HASHES, 18033 + TAIL)]
FIELDS = '<8sIIIIQQQQ16sQIII'


def up(n):
    return -(-n // SEGMENT) * SEGMENT


def parse(header, table, this, other):
    f = list(struct.unpack_from(FIELDS, header))
    size, count = f[12], f[11]
    if (f[0], f[2], f[5], f[6], size) != (b'EFI PART', 92, this, other, 128) or not 1 <= count <= 128:
        sys.exit('分区表头不对')
    if zlib.crc32(header[:16] + bytes(4) + header[20:92]) != f[3] or zlib.crc32(table[:count * 128]) != f[13]:
        sys.exit('分区表校验和不对')
    return f, [table[i * 128:i * 128 + 128] for i in range(count)]


def name(entry):
    return entry[56:].decode('utf-16-le').rstrip('\0')


def span(entry):
    return struct.unpack_from('<QQ', entry, 32)


def check_spans(entries, first, last):
    """每个分区单独核对：起点不大于终点，而且在分区表允许的范围里。再按起点排序，确认互不重叠。"""
    spans = sorted((*span(e), name(e)) for e in entries if e[:16] != bytes(16))
    for a, b, label in spans:
        if not first <= a <= b <= last:
            sys.exit(f'{label} 的范围不对：{a}-{b}，应当在 {first}-{last} 里')
    for one, two in zip(spans, spans[1:]):
        if one[1] >= two[0]:
            sys.exit(f'{one[2]} 和 {two[2]} 重叠')


def rebuild(f, entries):
    table = b''.join(entries)
    f = [*f[:3], 0, *f[4:13], zlib.crc32(table)]
    head = bytearray(struct.pack(FIELDS, *f))
    struct.pack_into('<I', head, 16, zlib.crc32(head))
    return bytes(head).ljust(BLOCK, b'\0'), table.ljust(4 * BLOCK, b'\0')


def superblock(data):
    """返回文件系统的块数。两份必须一致，而且是单设备、4 KiB 块、一段一节的普通布局。"""
    one, two = data[1024:4096], data[BLOCK + 1024:BLOCK + 4096]
    word = lambda at: struct.unpack_from('<I', one, at)[0]
    if one != two or word(0) != 0xF2F52010 or (word(16), word(20), word(24)) != (12, 9, 1) or one[2201] or word(2180) & 2:
        sys.exit('F2FS 的两份超级块不一致，或者布局不支持')
    return struct.unpack_from('<Q', one, 36)[0]


def programs(host):
    """编译平板上要用的两个程序。"""
    here, built = Path(__file__).resolve().parent, {}
    with tempfile.TemporaryDirectory() as folder:
        for name in ('shrink', 'layout'):
            out = Path(folder) / name
            subprocess.run(['clang', *([] if host else ['--target=aarch64-linux-gnu']), '-nostdlib', '-static', '-ffreestanding',
                            '-fuse-ld=lld', '-O2', here / f'{name}.c', '-o', out], check=True)
            built[name] = out.read_bytes()
    return built


def publish(directory, files):
    """把整套方案放进一个新的目录，返回它。先写在旁边的临时目录里，读回核对，最后一次改名。"""
    listed = ''.join(f'{hashlib.sha256(data).hexdigest()}  {label}\n' for label, data in files.items()).encode()
    target = directory / f'plan-{hashlib.sha256(listed).hexdigest()[:8]}'
    part = directory / f'{target.name}.part{os.getpid()}'
    part.mkdir()                         # 已经有这个目录时在这里报错，不动里面的东西
    try:
        for label, data in {**files, 'SHA256SUMS': listed}.items():
            with open(part / label, 'xb') as f:
                f.write(data)
                f.flush()
                os.fsync(f.fileno())
            if (part / label).read_bytes() != data:
                sys.exit(f'{label} 写入后读回不一致')
        os.rename(part, target)
    except BaseException:
        shutil.rmtree(part, ignore_errors=True)
        raise
    return target


def capacity(text):
    try:
        value = int(text)
    except ValueError:
        value = 0
    if value <= 0:
        raise argparse.ArgumentTypeError(f'{text} 不是正整数')
    return value


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('directory', type=Path)
    p.add_argument('--data-gib', type=capacity, default=100)
    p.add_argument('--host', action='store_true')
    a = p.parse_args()
    read = lambda n, size: data if len(data := (a.directory / n).read_bytes()) == size else sys.exit(f'{n} 的大小不对')
    primary, backup = read('primary.before', 6 * BLOCK), read('backup.before', 5 * BLOCK)
    last = struct.unpack_from('<Q', primary, BLOCK + 32)[0]
    f, entries = parse(primary[BLOCK:2 * BLOCK], primary[2 * BLOCK:], 1, last)
    g, others = parse(backup[4 * BLOCK:], backup[:4 * BLOCK], last, 1)
    if entries != others or f[7:10] != g[7:10] or f[10] != 2 or g[10] != last - 4:
        sys.exit('两份分区表不一致')
    if not 6 <= f[7] <= f[8] <= last - 5:
        sys.exit('分区表的可用范围和分区表自己重叠')
    check_spans(entries, f[7], f[8])
    used = [i for i, e in enumerate(entries) if e[:16] != bytes(16)]
    names = [name(entries[i]) for i in used]
    if names.count('userdata') != 1 or any(n.startswith('ipados-') for n in names):
        sys.exit('找不到唯一的 userdata，或者已经有 iPadOS 分区')
    index = names.index('userdata')
    index = used[index]
    first, end = span(entries[index])
    if any(span(entries[i])[1] >= first for i in used if i != index):
        sys.exit('userdata 不是最后一个分区')

    wanted = [*SYSTEM, ('ipados-data', APFS, a.data_gib << 18)]
    start = (f[8] + 1 - sum(up(n) for _, _, n in wanted)) // SEGMENT * SEGMENT
    limit = start - first
    supers = read('super.before', 2 * BLOCK)
    filesystem = superblock(supers)
    if limit <= SEGMENT:
        sys.exit(f'放不下：iPadOS 的分区要占 {sum(up(n) for _, _, n in wanted)} 块，userdata 一共只有 {end - first + 1} 块')
    if not limit < filesystem <= end - first + 1:
        sys.exit('userdata 不需要缩小，或者大小不对')
    # 内核按整段去掉末尾，不足一段的零头保留在新的大小里
    request = (limit - filesystem % SEGMENT) // SEGMENT * SEGMENT
    expected = filesystem - (filesystem - request) // SEGMENT * SEGMENT
    if not 0 < request <= expected <= limit:
        sys.exit('算出的文件系统大小不对')

    after = list(entries)
    after[index] = after[index][:40] + struct.pack('<Q', start - 1) + after[index][48:]
    free, at, lines = [i for i, e in enumerate(entries) if e == bytes(128)], start, []
    if len(free) < len(wanted):
        sys.exit('分区表没有足够的空位')
    for slot, (label, kind, blocks) in zip(free, wanted):
        after[slot] = (kind.bytes_le + uuid.uuid4().bytes_le + struct.pack('<QQQ', at, at + up(blocks) - 1, 0)
                       + label.encode('utf-16-le').ljust(72, b'\0'))
        lines.append((slot + 1, label, at, up(blocks)))
        at += up(blocks)
    head, table = rebuild(f, after)
    new_primary = primary[:BLOCK] + head + table
    head, table = rebuild(g, after)
    new_backup = table + head

    # 用独立的方式核对结果：重新解析，确认每个分区的范围都对，而且只有预期的字节变了
    _, one = parse(new_primary[BLOCK:2 * BLOCK], new_primary[2 * BLOCK:], 1, last)
    _, two = parse(new_backup[4 * BLOCK:], new_backup[:4 * BLOCK], last, 1)
    if one != two or len(new_primary) != len(primary) or len(new_backup) != len(backup):
        sys.exit('生成的分区表不对')
    check_spans(one, f[7], f[8])
    for label, _, blocks in wanted:
        a0, b0 = next(span(e) for e in one if name(e) == label)
        if a0 % SEGMENT or b0 - a0 + 1 != up(blocks) or a0 <= span(one[index])[1]:
            sys.exit(f'{label} 的位置或大小不对')
    changed = [i for i in range(len(entries)) if one[i] != entries[i]]
    if changed != sorted([index, *free[:len(wanted)]]) or one[index][:40] != entries[index][:40] or one[index][48:] != entries[index][48:]:
        sys.exit('改动了不该改的分区')

    environment = ''.join(f'{k}={v}\n' for k, v in dict(
        DISK_BYTES=(last + 1) * BLOCK, BACKUP_AT=last - 4, USER_AT=first, USER_BYTES=(end - first + 1) * BLOCK, LIMIT=limit,
        FILESYSTEM=filesystem, REQUEST=request, EXPECTED=expected).items())
    target = publish(a.directory, {
        'primary.before': primary, 'backup.before': backup, 'super.before': supers, 'primary.after': new_primary, 'backup.after': new_backup,
        'plan.env': environment.encode(), 'on-pad.sh': Path(__file__).with_name('on-pad.sh').read_bytes(), **programs(a.host)})

    gib = lambda n: f'{n * BLOCK / 2**30:7.1f} GiB'
    print(f'  {index + 1:2} userdata         {first:9}-{start - 1:9} {gib(limit)}（原来 {gib(end - first + 1).strip()}）')
    for slot, label, at, blocks in lines:
        print(f'  {slot:2} {label:16} {at:9}-{at + blocks - 1:9} {gib(blocks)}')
    print(f'  其余 {len(used) - 1} 个分区不变')
    print(f'方案在 {target}')


if __name__ == '__main__':
    main()
