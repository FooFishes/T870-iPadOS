#!/usr/bin/env python3
"""把 iPadOS 系统盘镜像里的 APFS 容器放进 4 KiB 块的 GPT 磁盘，供 QEMU 的 UFS 使用。

用法：make-disk.py <userdata-root.img> <userdata-root.json> <输出文件>
      make-disk.py --data <磁盘> <数据卷镜像>    给已有的磁盘加上 ipados-data 分区，或换掉其中的内容

先写同目录的临时文件，全部成功才换掉原来的输出；出错时原来的文件不变。--data 直接改磁盘文件，但会先检查完镜像；
中途失败时磁盘里没有 ipados-data，重新运行即可。

原始的 OS 镜像自带一层 512 字节扇区的 GPT，里面的 APFS 没有按 4 KiB 对齐，不能直接放在 UFS 上。这层 GPT 的校验和、分区范围都要对；
两个系统镜像还要与 json 里各自的 SHA-256 相符。
这里取出容器本身，每个容器占一个类型为 Apple_APFS 的分区，由系统自己的分区和 APFS 驱动识别。
另外生成 ipados-hashes 分区，并打印要写进 board.toml 的 gts7l-root-policy，格式见 package/Gts7lUfs/RootPolicy.h。
策略只取决于 Apple 的 IPSW，不含设备信息。
"""
import hashlib
import json
import os
import struct
import sys
import uuid
import zlib

BLOCK, ALIGN = 4096, 256
APFS = uuid.UUID('7C3457EF-0000-11AA-AA11-00306543ECAC')
TAIL = 65                                  # ipados-hashes 末尾留空：64 块重启记录，1 块启动菜单的默认项
HASHES = uuid.UUID('5B0F2D0A-6F0E-4C57-9E0B-6774376C6873')  # 本项目自己的类型
VOLUMES = {'OS': '04769D26-2CA0-4825-B443-E2E5F88300F2', 'SystemOS': '8846FE78-2910-4297-AF97-D59BB6F8FC16'}


def read(image, offset, size):
    """读满 size 字节。少一个字节也不行：后面的内容会错位，或者被当成空白。"""
    image.seek(offset)
    data = image.read(size)
    if len(data) != size:
        sys.exit(f'{image.name} 不完整：{offset} 字节处应当有 {size} 字节，只有 {len(data)} 字节')
    return data


def first_partition(image, offset, end):
    """外层 GPT（512 字节扇区）第一个分区的起止字节。表头和分区表的校验和要对，分区要在可用范围和 end 之前。"""
    head = read(image, offset + 512, 92)
    magic, _, size, crc, _, this, _, first, last, _, table, count, width, entries_crc = struct.unpack('<8sIIIIQQQQ16sQIII', head)
    if (magic, size, this, width) != (b'EFI PART', 92, 1, 128) or not 1 <= count <= 128 or zlib.crc32(head[:16] + bytes(4) + head[20:]) != crc:
        sys.exit(f'{image.name} 外层的分区表头不对')
    entries = read(image, offset + table * 512, count * 128)
    if zlib.crc32(entries) != entries_crc:
        sys.exit(f'{image.name} 外层的分区表校验和不对')
    if entries[:16] != APFS.bytes_le:
        sys.exit('第一个分区不是 APFS')
    start, stop = struct.unpack_from('<QQ', entries, 32)
    if not first <= start <= stop <= last or offset + (stop + 1) * 512 > end:
        sys.exit(f'{image.name} 外层第一个分区的范围不对：{start}-{stop}')
    return offset + start * 512, offset + (stop + 1) * 512


def container(image, offset, end):
    """容器在镜像里的字节偏移和长度。整个容器都要在 end 之前；外面有一层 GPT 时，还要在它的分区里。"""
    length = os.fstat(image.fileno()).st_size
    if end > length:
        sys.exit(f'{image.name} 不完整：应当至少有 {end} 字节，文件只有 {length} 字节')
    head = read(image, offset, BLOCK)
    if head[512:520] == b'EFI PART':
        offset, end = first_partition(image, offset, end)
        head = read(image, offset, BLOCK)
    magic, size, count = struct.unpack_from('<4sIQ', head, 32)
    if magic != b'NXSB' or size != BLOCK or not count:
        sys.exit(f'{offset:#x} 处不是 4 KiB 块的 APFS 容器')
    if offset + count * size > end:
        sys.exit(f'{image.name} 里的容器有 {count * size} 字节，它的分区或镜像只有 {end - offset} 字节')
    return offset, count * size


def check_window(image, window):
    """镜像里的这一段与报告里的 SHA-256 相同。后面的逐块校验只能说明写入的和这里读到的一样，说明不了来源是好的。"""
    whole = hashlib.sha256()
    for n in range(0, window['size'], 16 << 20):
        whole.update(read(image, window['offset'] + n, min(window['size'] - n, 16 << 20)))
    if whole.hexdigest() != window.get('sha256'):
        sys.exit(f'{window["name"]} 与报告里的 SHA-256 不符，或者报告里没有')


def separate(output, *inputs):
    """输出不能是任何一个输入，换个写法、符号链接和硬链接也不行。"""
    for path in inputs:
        if os.path.realpath(output) == os.path.realpath(path) or os.path.exists(output) and os.path.samefile(output, path):
            sys.exit(f'输出 {output} 和输入 {path} 是同一个文件')


def pages(data):
    return data.ljust((len(data) + BLOCK - 1) // BLOCK * BLOCK, b'\0')


def digests(data):
    view = memoryview(data)
    return b''.join(hashlib.sha256(view[i:i + BLOCK]).digest() for i in range(0, len(data), BLOCK))


def entry(kind, name, first, blocks):
    return (kind.bytes_le + uuid.uuid5(uuid.NAMESPACE_DNS, name).bytes_le + struct.pack('<QQQ', first, first + blocks - 1, 0)
            + name.encode('utf-16-le').ljust(72, b'\0'))


def header(this, other, table, crc, blocks):
    body = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, 0, 0, this, other, 6, blocks - 7,
                       uuid.UUID(int=870).bytes_le, table, 128, 128, crc)
    return (body[:16] + struct.pack('<I', zlib.crc32(body)) + body[20:]).ljust(BLOCK, b'\0')


def write_table(disk, entries, total):
    entries = entries.ljust(128 * 128, b'\0')
    crc = zlib.crc32(entries)
    mbr = bytearray(BLOCK)
    mbr[446:462] = struct.pack('<BBBBBBBBII', 0, 0, 2, 0, 0xee, 0xff, 0xff, 0xff, 1, min(total - 1, 0xffffffff))
    mbr[510:512] = b'\x55\xaa'
    disk.seek(0)
    disk.write(mbr + header(1, total - 1, 2, crc, total) + entries)
    disk.truncate((total - 5) * BLOCK)
    disk.seek((total - 5) * BLOCK)
    disk.write(entries + header(total - 1, 1, total - 5, crc, total))


def add_data(output, source):
    separate(output, source)
    with open(output, 'r+b') as disk, open(source, 'rb') as image:
        offset, size = container(image, 0, os.fstat(image.fileno()).st_size)
        if read(disk, BLOCK, 8) != b'EFI PART':
            sys.exit(f'{output} 没有 GPT')
        table = read(disk, 2 * BLOCK, 128 * 128)
        entries = [table[i:i + 128] for i in range(0, len(table), 128) if table[i:i + 16] != bytes(16)]
        entries = [e for e in entries if e[56:128].decode('utf-16-le').rstrip('\0') != 'ipados-data']
        if not entries:
            sys.exit(f'{output} 里没有别的分区')
        at = (max(struct.unpack_from('<Q', e, 40)[0] for e in entries) + ALIGN) // ALIGN * ALIGN
        blocks, kept = size // BLOCK, b''.join(entries)

        def without():      # 去掉旧数据，磁盘变成没有 ipados-data 的样子
            disk.truncate(at * BLOCK)
            write_table(disk, kept, at + ALIGN)

        without()           # 内容写完才把 ipados-data 加进分区表，半成品不会被当成数据卷
        try:
            disk.truncate(at * BLOCK)
            disk.truncate((at + blocks) * BLOCK)
            for n in range(0, size, 1 << 20):  # 只写不为零的部分，保持稀疏
                data = read(image, offset + n, min(1 << 20, size - n))
                if data.count(0) != len(data):
                    disk.seek(at * BLOCK + n)
                    disk.write(data)
            write_table(disk, kept + entry(APFS, 'ipados-data', at, blocks), (at + blocks + ALIGN - 1) // ALIGN * ALIGN + ALIGN)
        except BaseException:
            without()
            raise
    print(f'ipados-data: 第 {at} 块起，{blocks} 块')


def make(image, windows, disk):
    """把各个容器写进新的磁盘，返回 gts7l-root-policy 的内容。"""
    entries, at, tables, policy = b'', ALIGN, b'', b''
    for window in windows:
        check_window(image, window)
        offset, size = container(image, window['offset'], window['offset'] + window['size'])
        blocks, name = size // BLOCK, 'ipados-' + window['name'].lower()
        entries += entry(APFS, name, at, blocks)
        hashes = []
        disk.seek(at * BLOCK)
        for n in range(0, size, 16 << 20):
            data = read(image, offset + n, min(size - n, 16 << 20))
            disk.write(data)
            hashes.append(digests(data))
        leaves = pages(b''.join(hashes))
        directory = pages(digests(leaves))
        tables += directory + leaves
        policy += (name.encode().ljust(24, b'\0') + uuid.UUID(VOLUMES[window['name']]).bytes + struct.pack('<Q', blocks)
                   + hashlib.sha256(directory).digest())
        print(f'{name}: 第 {at} 块起，{blocks} 块')
        at = (at + blocks + ALIGN - 1) // ALIGN * ALIGN
    blocks = len(tables) // BLOCK + TAIL    # 末尾没有写过，读出来全是 0
    entries += entry(HASHES, 'ipados-hashes', at, blocks)
    disk.seek(at * BLOCK)
    disk.write(tables)
    print(f'ipados-hashes: 第 {at} 块起，{blocks} 块')
    write_table(disk, entries, (at + blocks + ALIGN - 1) // ALIGN * ALIGN + ALIGN)
    return policy


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    if sys.argv[1] == '--data':
        return add_data(*sys.argv[2:])
    source, report, output = sys.argv[1:]
    separate(output, source, report)
    with open(report, encoding='utf-8') as f:
        windows = json.load(f)['windows']
    if not windows:
        sys.exit(f'{report} 里没有分区')
    target = os.path.realpath(output)
    part = f'{target}.part{os.getpid()}'
    with open(source, 'rb') as image:
        disk = open(part, 'xb')          # 已经有这个文件时在这里报错，不覆盖也不删除它
        try:
            with disk:
                policy = make(image, windows, disk)
                disk.flush()
                os.fsync(disk.fileno())
            os.replace(part, target)
        except BaseException:
            os.unlink(part)
            raise
    print(f'{output}：{os.path.getsize(output)} 字节')
    print(f'gts7l-root-policy = "{policy.hex()}"')


if __name__ == '__main__':
    main()
