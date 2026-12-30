#!/usr/bin/env python3
"""检查系统盘镜像、打包数据卷，由 write-system.sh 在 WSL 里调用。只读系统盘，不接触平板。

  image.py <系统盘> <输出目录> <分区名…>

核对分区表和这些分区的内容，每个分区输出一行：名称 起始块 块数 平板上至少的块数 摘要 第 0 块的摘要。
再给每个系统分区输出一行：version 名称 第 0 块的摘要，用来看平板上现在的是不是这一版。
分区里有 ipados-data 时打包到输出目录：不为零的块合成 data.bin，位置写在 runs，第 0 块单独放在 head.bin。
系统盘只打开一次，从头到尾是同一个文件，期间被改过就算失败，所以各个分区一定来自同一版。

摘要是把第 0 块当作全 0 算的，因为 write-system.sh 核对完其余部分才写第 0 块；第 0 块另有自己的摘要。
ipados-data 不算摘要，都输出 -：要写的内容已经在输出目录里，不会再读系统盘。
ipados-hashes 的块数只算校验数据，后面的块在平板上存放重启记录和启动菜单的默认项，不能覆盖。
任何一处读不满、读错或者内容对不上都返回非 0，这时平板上还什么都没有改。
"""
import errno
import hashlib
import os
import struct
import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import plan  # noqa: E402

BLOCK, STEP = plan.BLOCK, 1024       # 每次读 4 MiB
HASHED = ('ipados-os', 'ipados-systemos')
ZEROS = bytes(STEP * BLOCK)
sha = lambda data: hashlib.sha256(data).digest()
pages = lambda size: -(-size // BLOCK)


class Disk:
    def __init__(self, path):
        self.path, self.file = path, open(path, 'rb', buffering=0)
        self.opened = self.version()
        size = os.fstat(self.file.fileno()).st_size
        last = size // BLOCK - 1
        if size % BLOCK or last < 11:
            sys.exit(f'{path} 的长度不对：{size} 字节')
        _, one = plan.parse(self.read(1, 1), self.read(2, 4), 1, last)
        _, two = plan.parse(self.read(last, 1), self.read(last - 4, 4), last, 1)
        if one != two:
            sys.exit(f'{path} 的两份分区表不一致')
        plan.check_spans(one, 6, last - 5)
        self.parts = {plan.name(e): (plan.span(e)[0], plan.span(e)[1] - plan.span(e)[0] + 1) for e in one if e[:16] != bytes(16)}

    def version(self):
        """文件被写过、截断过，或者被另一个同名的文件换掉，这几项就会变。"""
        now = os.fstat(self.file.fileno())
        return now.st_size, now.st_mtime_ns, now.st_ctime_ns

    def read(self, block, count):
        """读满 count 块。"""
        at, end, parts = block * BLOCK, (block + count) * BLOCK, []
        while at < end:
            data = os.pread(self.file.fileno(), end - at, at)
            if not data:
                sys.exit(f'{self.path} 在 {at} 字节处就结束了，应当至少有 {end} 字节')
            parts.append(data)
            at += len(data)
        return parts[0] if len(parts) == 1 else b''.join(parts)

    def part(self, label):
        if label not in self.parts:
            sys.exit(f'系统盘里没有 {label}')
        return self.parts[label]

    def steps(self, label, start=0, end=None):
        """依次给出分区里第 start 块到第 end 块之前的内容：(分区里的块号, 数据)。"""
        first, blocks = self.part(label)
        end = blocks if end is None else end
        for at in range(start, end, STEP):
            count = min(STEP, end - at)
            yield at, self.read(first + at, count)
            # 分区有 100 GiB，读过的不留在文件缓存里
            os.posix_fadvise(self.file.fileno(), (first + at) * BLOCK, count * BLOCK, os.POSIX_FADV_DONTNEED)

    def container(self, label):
        """分区里是一个完整的 APFS 容器，大小和分区相同。"""
        first, blocks = self.part(label)
        magic, size, count = struct.unpack_from('<4sIQ', self.read(first, 1), 32)
        if (magic, size, count) != (b'NXSB', BLOCK, blocks):
            sys.exit(f'{label} 里不是大小相符的 APFS 容器：{magic!r}，{count} 块，分区是 {blocks} 块')


def leaves_of(disk):
    """ipados-hashes 里每个系统分区的逐块摘要，和它们一共占的块数。布局见 make-disk.py：依次是目录和摘要，目录是摘要每一块的摘要。"""
    first, blocks = disk.part('ipados-hashes')
    at, found = first, {}
    for label in HASHED:
        count = pages(disk.part(label)[1] * 32)
        if at + pages(count * 32) + count > first + blocks:
            sys.exit('ipados-hashes 放不下校验数据')
        directory, leaves = disk.read(at, pages(count * 32)), disk.read(at + pages(count * 32), count)
        listed = b''.join(sha(leaves[i:i + BLOCK]) for i in range(0, len(leaves), BLOCK))
        if directory != listed.ljust(len(directory), b'\0'):
            sys.exit(f'ipados-hashes 里 {label} 的校验数据不完整')
        found[label] = leaves
        at += pages(count * 32) + count
    if any(data != ZEROS[:len(data)] for _, data in disk.steps('ipados-hashes', at - first)):
        sys.exit('ipados-hashes 的校验数据后面应当全为 0')
    return found, at - first


def digest(disk, label, blocks, leaves):
    """分区的摘要（第 0 块当作全 0）和第 0 块自己的摘要。"""
    whole, head = hashlib.sha256(), ''
    for at, data in disk.steps(label, 0, blocks):
        if leaves is not None:
            view = memoryview(data)
            listed = b''.join(sha(view[i:i + BLOCK]) for i in range(0, len(data), BLOCK))
            if listed != leaves[at * 32:at * 32 + len(listed)]:
                sys.exit(f'{label} 第 {at} 块起的 {len(data) // BLOCK} 块里，有的内容与 ipados-hashes 不符')
        if not at:
            head, data = sha(data[:BLOCK]).hex(), bytes(BLOCK) + data[BLOCK:]
        whole.update(data)
    return whole.hexdigest(), head


def check(path, folder, labels):
    disk = Disk(path)
    leaves, used = leaves_of(disk) if set(labels) - {'ipados-data'} else ({}, 0)
    lines = []
    for label in labels:
        first, blocks = disk.part(label)
        room = blocks
        if label == 'ipados-hashes':
            blocks, room = used, used + plan.TAIL
        else:
            disk.container(label)
        lines.append((label, first, blocks, room, *(('-', '-') if label == 'ipados-data' else digest(disk, label, blocks, leaves.get(label)))))
    lines += [('version', label, sha(disk.read(disk.part(label)[0], 1)).hex()) for label in (*HASHED, 'ipados-hashes')]
    if 'ipados-data' in labels:
        pack(disk, Path(folder))
    if disk.version() != disk.opened:
        sys.exit(f'{path} 在检查期间变了，重新运行')
    for line in lines:
        print(*line)


def data_ranges(file, start, end):
    """[start, end) 里有内容的字节范围。只有 ENXIO 表示后面没有内容了；读错不能当成结束，否则后面的内容会丢掉。"""
    at = start
    while at < end:
        try:
            at = os.lseek(file, at, os.SEEK_DATA)
        except OSError as error:
            if error.errno != errno.ENXIO:
                raise
            return
        if at >= end:
            return
        stop = min(os.lseek(file, at, os.SEEK_HOLE), end)
        yield at, stop
        at = stop


def pack(disk, folder):
    first, blocks = disk.part('ipados-data')
    runs, total, done = [], 0, 1                      # done：已经处理到分区里的第几块，第 0 块不在这里
    with open(folder / 'data.bin', 'wb') as out:
        for start, stop in data_ranges(disk.file.fileno(), first * BLOCK, (first + blocks) * BLOCK):
            begin, end = max(done, start // BLOCK - first), pages(stop) - first
            for at in range(begin, end, STEP):
                data = disk.read(first + at, min(STEP, end - at))
                for i in range(0, len(data), BLOCK):
                    page = data[i:i + BLOCK]
                    if page == ZEROS[:BLOCK]:
                        continue
                    block = at + i // BLOCK
                    if runs and sum(runs[-1]) == block:
                        runs[-1][1] += 1
                    else:
                        runs.append([block, 1])
                    out.write(page)
                    total += 1
            done = max(done, end)
    (folder / 'head.bin').write_bytes(disk.read(first, 1))
    (folder / 'runs').write_text(''.join(f'{start} {count}\n' for start, count in runs), newline='\n')
    replay(disk, folder, runs, total)
    print(f'数据卷有 {total + 1} 块有内容，分 {len(runs)} 段', file=sys.stderr)


def replay(disk, folder, runs, total):
    """不看稀疏信息，从头到尾顺序读一遍分区，与打包的结果逐块比较。"""
    packed, pending = memoryview((folder / 'data.bin').read_bytes()), [list(r) for r in reversed(runs)]
    if len(packed) != total * BLOCK:
        sys.exit('data.bin 没有写完整')
    for at, data in disk.steps('ipados-data'):
        end = at + len(data) // BLOCK
        if not pending or pending[-1][0] >= end:
            wanted = ZEROS[:len(data)]
        else:
            wanted = bytearray(len(data))
            while pending and pending[-1][0] < end:
                start, count = pending[-1]
                take = min(count, end - start)
                wanted[(start - at) * BLOCK:(start - at + take) * BLOCK] = packed[:take * BLOCK]
                packed = packed[take * BLOCK:]
                if take == count:
                    pending.pop()
                else:
                    pending[-1] = [start + take, count - take]
        if at == 0:
            wanted = (folder / 'head.bin').read_bytes() + bytes(wanted[BLOCK:])
        if data != wanted:
            sys.exit(f'打包的结果与数据卷不同，在第 {at} 块起的 {len(data) // BLOCK} 块里')


if __name__ == '__main__':
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    check(sys.argv[1], sys.argv[2], sys.argv[3:])
