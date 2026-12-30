#!/usr/bin/env python3
"""从 APFS 容器里只读地取出一个目录，写成 tar，保留所有者、权限和时间。

  apfs.py [--at 起始块] 镜像 目录 输出.tar      目录例如 /private/var
  apfs.py [--at 起始块] 镜像 目录               只列出内容

支持封装的系统卷（哈希 B 树、单独的 extent 树）和普通卷。压缩文件只支持 zlib 和不压缩的存放方式，写出解压后的内容。
加密卷和其他压缩方式会报错，不写出错误的内容。
make-data.py 还用它修改自己做的数据卷：文件的所有者、权限，以及卷的 UUID。
"""
import argparse
import io
import stat
import struct
import sys
import tarfile
import zlib

BLOCK = 4096
INODE, XATTR, EXTENT, DREC = 3, 4, 8, 9
CHUNK = 65536   # 压缩文件每段的原始大小
ROOT_DIR = 2


def checksum(block):
    low = high = 0
    for word in struct.unpack_from('<1022I', block, 8):
        low = (low + word) % 0xffffffff
        high = (high + low) % 0xffffffff
    first = 0xffffffff - (low + high) % 0xffffffff
    second = 0xffffffff - (low + first) % 0xffffffff
    return struct.pack('<II', first, second)


def checksum_ok(block):
    return bytes(block[:8]) == checksum(block)


def serial(block):
    """提交的编号，每次提交都更大。"""
    return struct.unpack_from('<Q', block, 16)[0]


def newest(blocks):
    """检查点区里最新的一份完好的容器超级块，没有时返回 None。卷有任何改动，都会先写一份编号更大的。"""
    return max((b for b in blocks if b[32:36] == b'NXSB' and checksum_ok(b)), key=serial, default=None)


def checkpoints(first):
    """检查点区的起始块和块数，取自容器的第 0 块。"""
    if first[32:36] != b'NXSB' or struct.unpack_from('<I', first, 36)[0] != BLOCK:
        sys.exit('起始块不是 4 KiB 块的 APFS 容器')
    return struct.unpack_from('<Q', first, 112)[0], struct.unpack_from('<I', first, 104)[0] & 0x7fffffff


class Tree:
    """B 树。resolve 把子节点的编号换成块号，None 表示编号就是块号。"""

    def __init__(self, volume, block, resolve=None):
        self.volume, self.root, self.resolve, self.cache = volume, block, resolve, {}

    def node(self, block):
        if block in self.cache:
            return self.cache[block]
        data = self.volume.read(block)
        flags, level, count, space, length = struct.unpack_from('<HHIHH', data, 32)
        if not flags & 0x10 and not checksum_ok(data):   # 哈希树的子节点没有对象头
            sys.exit(f'块 {block} 的校验和不对')
        toc = 56 + space
        keys, end = toc + length, BLOCK - (40 if flags & 1 else 0)
        rows = []
        for i in range(count):
            if flags & 4:
                key, value = struct.unpack_from('<HH', data, toc + 4 * i)
                rows.append((data[keys + key:end], data[end - value:end]))
            else:
                key, klen, value, vlen = struct.unpack_from('<HHHH', data, toc + 8 * i)
                rows.append((data[keys + key:keys + key + klen], b'' if value == 0xffff else data[end - value:end - value + vlen]))
        self.cache[block] = (level, rows)
        return level, rows

    def scan(self, low, high, order, block=None):
        """按顺序给出 low <= order(键) <= high 的记录。"""
        level, rows = self.node(self.root if block is None else block)
        marks = [order(key) for key, _ in rows]
        for i, (key, value) in enumerate(rows):
            if level == 0:
                if low <= marks[i] <= high:
                    yield key, value
            elif marks[i] <= high and (i + 1 == len(rows) or marks[i + 1] >= low):
                child = struct.unpack_from('<Q', value)[0]
                yield from self.scan(low, high, order, self.resolve(child) if self.resolve else child)


def pair(key):
    return struct.unpack_from('<QQ', key)


def record(key):
    word = struct.unpack_from('<Q', key)[0]
    return word & (1 << 60) - 1, word >> 60


class Volume:
    def __init__(self, path, at=0, writable=False):
        self.file, self.at = open(path, 'r+b' if writable else 'rb'), at
        first = self.read(0)
        base, count = checkpoints(first)
        self.top = top = newest(map(self.read, range(base, base + count))) or first
        container = self.omap(struct.unpack_from('<Q', top, 160)[0])
        volumes = [oid for oid in struct.unpack_from('<100Q', top, 184) if oid]
        if len(volumes) != 1:
            sys.exit(f'容器里有 {len(volumes)} 个卷，只支持 1 个')
        self.super_block = container(volumes[0])
        self.super = self.read(self.super_block)
        if self.super[32:36] != b'APSB' or not checksum_ok(self.super):
            sys.exit('卷的超级块不对')
        self.name = self.super[704:960].split(b'\0')[0].decode()
        kind, extents_kind = struct.unpack_from('<I', self.super, 116)[0], struct.unpack_from('<I', self.super, 1040)[0]
        objects, root = struct.unpack_from('<QQ', self.super, 128)
        resolve = None if kind >> 30 == 1 else self.omap(objects)
        sealed = struct.unpack_from('<Q', self.super, 56)[0] & 0x20
        # 封装卷里子节点的编号是相对根节点的
        self.files = Tree(self, resolve(root) if resolve else root, (lambda oid: resolve(oid + root)) if resolve and sealed else resolve)
        self.hashed = bool(struct.unpack_from('<Q', self.super, 56)[0] & 0x29)   # 不区分大小写、规范化或封装的卷
        extents = struct.unpack_from('<Q', self.super, 1032)[0]
        self.extents = Tree(self, extents) if extents and extents_kind >> 30 == 1 else None

    def read(self, block, count=1):
        self.file.seek((self.at + block) * BLOCK)
        data = self.file.read(count * BLOCK)
        if len(data) != count * BLOCK:
            sys.exit(f'块 {block} 超出镜像')
        return data

    def write(self, block, data):
        data = bytearray(data)
        data[:8] = checksum(data)
        self.file.seek((self.at + block) * BLOCK)
        self.file.write(data)

    def set_uuid(self, value):
        data = bytearray(self.super)
        data[240:256] = value.bytes
        self.write(self.super_block, data)

    def set_owners(self, owners):
        """owners：inode 编号 -> (uid, gid, 权限)。直接改叶节点里的记录，返回改动的个数。"""
        if self.extents:
            sys.exit('不能修改封装的卷')
        changed, pending = 0, [self.files.root]
        while pending:
            block = pending.pop()
            data = bytearray(self.read(block))
            flags, level, count, space, length = struct.unpack_from('<HHIHH', data, 32)
            toc, end, dirty = 56 + space, BLOCK - (40 if flags & 1 else 0), False
            for i in range(count):
                key, _, value, _ = struct.unpack_from('<HHHH', data, toc + 8 * i)
                number, kind = record(data[toc + length + key:toc + length + key + 8])
                if level:
                    pending.append(self.files.resolve(struct.unpack_from('<Q', data, end - value)[0]))
                elif kind == INODE and number in owners:
                    uid, gid, mode = owners[number]
                    old = struct.unpack_from('<H', data, end - value + 80)[0]
                    struct.pack_into('<IIH', data, end - value + 72, uid, gid, old & 0o170000 | mode)
                    changed, dirty = changed + 1, True
            if dirty:
                self.write(block, data)
        self.files.cache.clear()
        return changed

    def omap(self, block):
        tree = Tree(self, struct.unpack_from('<Q', self.read(block), 48)[0])

        def resolve(oid):
            found = [value for _, value in tree.scan((oid, 0), (oid, 1 << 64), pair)]
            if not found:
                sys.exit(f'找不到对象 {oid}')
            return struct.unpack_from('<IIQ', found[-1])[2]
        return resolve

    def records(self, inode, kind):
        return self.files.scan((inode, kind), (inode, kind), record)

    def children(self, inode):
        for key, value in self.records(inode, DREC):
            name = key[12:12 + (struct.unpack_from('<I', key, 8)[0] & 0x3ff)] if self.hashed else key[10:]
            yield name.split(b'\0')[0].decode(), struct.unpack_from('<Q', value)[0]

    def inode(self, number):
        for _, value in self.records(number, INODE):
            break
        else:
            sys.exit(f'找不到 inode {number}')
        info = dict(zip(('private', 'mtime'), (struct.unpack_from('<Q', value, 8)[0], struct.unpack_from('<Q', value, 24)[0])), size=0)
        info['flags'], info['uid'], info['gid'], info['mode'] = struct.unpack_from('<IIIH', value, 68)
        if len(value) > 96:
            count = struct.unpack_from('<H', value, 92)[0]
            at = 96 + 4 * count
            for i in range(count):
                kind, _, size = struct.unpack_from('<BBH', value, 96 + 4 * i)
                if kind == 8:
                    info['size'] = struct.unpack_from('<Q', value, at)[0]
                at += (size + 7) & ~7
        return info

    def xattrs(self, number):
        for key, value in self.records(number, XATTR):
            flags, length = struct.unpack_from('<HH', value)
            yield key[10:].split(b'\0')[0].decode(), flags, value[4:4 + length]

    def content(self, info):
        return self.stream(info['private'], info['size'])

    def attribute(self, flags, value):
        """扩展属性的内容：直接存放，或另存为数据流。"""
        return value if flags & 2 else self.stream(*struct.unpack_from('<QQ', value))

    def stream(self, number, size):
        if self.extents:
            rows = self.extents.scan((number, 0), (number, 1 << 64), pair)
        else:
            rows = self.records(number, EXTENT)
        data = bytearray(size)
        for key, value in rows:
            offset = struct.unpack_from('<Q', key, 8)[0]
            length, block = struct.unpack_from('<QQ', value)
            length &= (1 << 56) - 1
            if block:
                part = self.read(block, length // BLOCK)[:max(0, size - offset)]
                data[offset:offset + len(part)] = part
        return bytes(data)


def unzip(chunk):
    """每段是一个 zlib 流；压不小的段原样存放，前面加一个低四位全为 1 的字节。"""
    return chunk[1:] if chunk[0] & 15 == 15 else zlib.decompress(chunk)


def decompress(path, header, fork):
    magic, kind, size = struct.unpack_from('<4sIQ', header)
    if magic != b'fpmc' or kind not in (3, 4, 9):
        sys.exit(f'{path} 的压缩方式 {kind} 不支持')
    if kind == 9:   # 没有压缩，前面有一个标记字节
        data = header[17:]
    elif kind == 3:
        data = unzip(header[16:])
    else:
        base = struct.unpack_from('>I', fork)[0] + 4
        count = struct.unpack_from('<I', fork, base)[0]
        parts = [struct.unpack_from('<II', fork, base + 4 + 8 * i) for i in range(count)]
        data = b''.join(unzip(fork[base + at:base + at + length]) for at, length in parts)
        if count != -(-size // CHUNK):
            sys.exit(f'{path} 的分段数不对')
    if len(data) != size:
        sys.exit(f'{path} 解压后的大小不对')
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--at', type=int, default=0)
    parser.add_argument('--skip-bad', action='store_true', help='跳过读不出来的文件并在最后列出，用于查看启动后的数据卷')
    parser.add_argument('image')
    parser.add_argument('directory')
    parser.add_argument('output', nargs='?')
    args = parser.parse_args()
    volume = Volume(args.image, args.at)
    number = ROOT_DIR
    for part in filter(None, args.directory.split('/')):
        number = dict(volume.children(number)).get(part) or sys.exit(f'{volume.name} 里没有 {args.directory}')
    out = tarfile.open(args.output, 'w', format=tarfile.PAX_FORMAT) if args.output else None
    count = total = 0
    bad = []

    def walk(number, path):
        try:
            one(number, path)
        except (SystemExit, struct.error, zlib.error, IndexError) as error:
            if not args.skip_bad:
                raise
            bad.append(f'{path}：{error}')

    def one(number, path):
        nonlocal count, total
        info = volume.inode(number)
        item, data = tarfile.TarInfo(path), b''
        item.uid, item.gid, item.mode, item.mtime = info['uid'], info['gid'], stat.S_IMODE(info['mode']), info['mtime'] // 10**9
        attributes = {name: (flags, value) for name, flags, value in volume.xattrs(number)}
        kind = stat.S_IFMT(info['mode'])
        if kind == stat.S_IFDIR:
            item.type = tarfile.DIRTYPE
        elif kind == stat.S_IFLNK:
            item.type, item.linkname = tarfile.SYMTYPE, attributes.pop('com.apple.fs.symlink')[1].split(b'\0')[0].decode()
        elif kind == stat.S_IFREG:
            if 'com.apple.decmpfs' in attributes:
                fork = attributes.pop('com.apple.ResourceFork', None)
                data = decompress(path, volume.attribute(*attributes.pop('com.apple.decmpfs')), fork and volume.attribute(*fork))
            else:
                data = volume.content(info)
            item.size = len(data)
        else:
            sys.exit(f'{path} 的类型 {kind:o} 不支持')
        print(f"{stat.filemode(info['mode'])} {item.uid:4} {item.gid:4} {item.size:9} {path}"
              + (f' -> {item.linkname}' if item.linkname else '') + (f'  [{", ".join(attributes)}]' if attributes else ''))
        count, total = count + 1, total + item.size
        if out:
            out.addfile(item, io.BytesIO(data))
        if kind == stat.S_IFDIR:
            for name, child in sorted(volume.children(number)):
                walk(child, f'{path}/{name}')

    walk(number, '.')
    if out:
        out.close()
    for line in bad:
        print(f'跳过 {line}', file=sys.stderr)
    print(f'{volume.name}：{count} 项，{total} 字节', file=sys.stderr)


if __name__ == '__main__':
    main()
