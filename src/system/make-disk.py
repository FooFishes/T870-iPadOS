#!/usr/bin/env python3
"""把 iPadOS 系统盘镜像里的 APFS 容器放进 4 KiB 块的 GPT 磁盘，供 QEMU 的 UFS 使用。

用法：make-disk.py <userdata-root.img> <userdata-root.json> <输出文件>
      make-disk.py --data <磁盘> <数据卷镜像>    给已有的磁盘加上 ipados-data 分区，或换掉其中的内容

原始的 OS 镜像自带一层 512 字节扇区的 GPT，里面的 APFS 没有按 4 KiB 对齐，不能直接放在 UFS 上。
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
HASHES = uuid.UUID('5B0F2D0A-6F0E-4C57-9E0B-6774376C6873')  # 本项目自己的类型
VOLUMES = {'OS': '04769D26-2CA0-4825-B443-E2E5F88300F2', 'SystemOS': '8846FE78-2910-4297-AF97-D59BB6F8FC16'}


def container(image, offset):
    """返回容器在镜像里的字节偏移和长度。"""
    image.seek(offset)
    head = image.read(BLOCK)
    if head[512:520] == b'EFI PART':
        table, = struct.unpack_from('<Q', head, 512 + 72)
        image.seek(offset + table * 512)
        entry = image.read(128)
        if entry[:16] != APFS.bytes_le:
            sys.exit('第一个分区不是 APFS')
        offset += struct.unpack_from('<Q', entry, 32)[0] * 512
        image.seek(offset)
        head = image.read(BLOCK)
    magic, size, count = struct.unpack_from('<4sIQ', head, 32)
    if magic != b'NXSB' or size != BLOCK:
        sys.exit(f'{offset:#x} 处不是 4 KiB 块的 APFS 容器')
    return offset, count * size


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
    with open(output, 'r+b') as disk, open(source, 'rb') as image:
        disk.seek(BLOCK)
        if disk.read(8) != b'EFI PART':
            sys.exit(f'{output} 没有 GPT')
        disk.seek(2 * BLOCK)
        table = disk.read(128 * 128)
        entries = [table[i:i + 128] for i in range(0, len(table), 128) if table[i:i + 16] != bytes(16)]
        entries = [e for e in entries if e[56:128].decode('utf-16-le').rstrip('\0') != 'ipados-data']
        at = (max(struct.unpack_from('<Q', e, 40)[0] for e in entries) + ALIGN) // ALIGN * ALIGN
        _, size = container(image, 0)
        blocks = size // BLOCK
        disk.truncate(at * BLOCK)          # 去掉旧的备份分区表和旧数据
        disk.truncate((at + blocks) * BLOCK)
        for n in range(0, size, 1 << 20):  # 只写不为零的部分，保持稀疏
            image.seek(n)
            data = image.read(min(1 << 20, size - n))
            if data.count(0) != len(data):
                disk.seek(at * BLOCK + n)
                disk.write(data)
        write_table(disk, b''.join(entries) + entry(APFS, 'ipados-data', at, blocks), (at + blocks + ALIGN - 1) // ALIGN * ALIGN + ALIGN)
    print(f'ipados-data: 第 {at} 块起，{blocks} 块')


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    if sys.argv[1] == '--data':
        return add_data(*sys.argv[2:])
    source, report, output = sys.argv[1:]
    windows = json.load(open(report, encoding='utf-8'))['windows']
    with open(source, 'rb') as image, open(output, 'wb') as disk:
        entries, at, tables, policy = b'', ALIGN, b'', b''
        for window in windows:
            offset, size = container(image, window['offset'])
            if offset + size > window['offset'] + window['size']:
                sys.exit(f'{window["name"]} 的容器超出镜像')
            blocks, name = size // BLOCK, 'ipados-' + window['name'].lower()
            entries += entry(APFS, name, at, blocks)
            hashes = []
            image.seek(offset)
            disk.seek(at * BLOCK)
            while size:
                data = image.read(min(size, 16 << 20))
                if not data:
                    sys.exit('镜像不完整')
                disk.write(data)
                hashes.append(digests(data))
                size -= len(data)
            leaves = pages(b''.join(hashes))
            directory = pages(digests(leaves))
            tables += directory + leaves
            policy += (name.encode().ljust(24, b'\0') + uuid.UUID(VOLUMES[window['name']]).bytes + struct.pack('<Q', blocks)
                       + hashlib.sha256(directory).digest())
            print(f'{name}: 第 {at} 块起，{blocks} 块')
            at = (at + blocks + ALIGN - 1) // ALIGN * ALIGN
        blocks = len(tables) // BLOCK
        entries += entry(HASHES, 'ipados-hashes', at, blocks)
        disk.seek(at * BLOCK)
        disk.write(tables)
        print(f'ipados-hashes: 第 {at} 块起，{blocks} 块')
        total = (at + blocks + ALIGN - 1) // ALIGN * ALIGN + ALIGN
        write_table(disk, entries, total)
    print(f'{output}：{os.path.getsize(output)} 字节')
    print(f'gts7l-root-policy = "{policy.hex()}"')


main()
