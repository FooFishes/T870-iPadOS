#!/usr/bin/env python3
"""生成 QEMU 用的 UFS 测试盘：4 KiB 块，带 GPT，分区里是可以核对的内容。

用法：make-disk.py <输出文件>
没有任何真机数据。第二个分区的类型是 Apple_HFS，内核会把它当作根磁盘的候选。
"""
import struct
import sys
import uuid
import zlib

BLOCK, BLOCKS = 4096, 16384
LINUX = uuid.UUID('0FC63DAF-8483-4772-8E79-3D69D8477DE4')
HFS = uuid.UUID('48465300-0000-11AA-AA11-00306543ECAC')
PARTS = [('boot', LINUX, 64, 1087), ('rootcandidate', HFS, 2048, 6143), ('userdata', LINUX, 8192, 16000)]


def header(this, other, table, crc):
    body = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, 0, 0, this, other, 6, BLOCKS - 7,
                       uuid.UUID(int=870).bytes_le, table, 128, 128, crc)
    return (body[:16] + struct.pack('<I', zlib.crc32(body)) + body[20:]).ljust(BLOCK, b'\0')


def main():
    disk = bytearray(b''.join(struct.pack('<QQ', n, ~n & (1 << 64) - 1) * (BLOCK // 16) for n in range(BLOCKS)))
    entries = b''.join(kind.bytes_le + uuid.UUID(int=i + 1).bytes_le + struct.pack('<QQQ', first, last, 0)
                       + name.encode('utf-16-le').ljust(72, b'\0') for i, (name, kind, first, last) in enumerate(PARTS))
    entries = entries.ljust(128 * 128, b'\0')
    crc = zlib.crc32(entries)
    mbr = bytearray(BLOCK)
    mbr[446:462] = struct.pack('<B3sB3sII', 0, b'\0\2\0', 0xEE, b'\xff' * 3, 1, BLOCKS - 1)
    mbr[510:512] = b'\x55\xaa'
    put = lambda lba, data: disk.__setitem__(slice(lba * BLOCK, lba * BLOCK + len(data)), data)
    put(0, mbr)
    put(1, header(1, BLOCKS - 1, 2, crc))
    put(2, entries)
    put(BLOCKS - 5, entries)
    put(BLOCKS - 1, header(BLOCKS - 1, 1, BLOCKS - 5, crc))
    open(sys.argv[1], 'wb').write(disk)


if __name__ == '__main__':
    main()
