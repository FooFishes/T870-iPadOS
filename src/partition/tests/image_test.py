#!/usr/bin/env python3
"""image.py 的测试，由 run.sh 运行。系统盘用 make-disk.py 现做，只有几十 MB。"""
import errno
import hashlib
import importlib.util
import io
import os
import random
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

HERE = Path(__file__).resolve().parent
BLOCK = 4096
sys.dont_write_bytecode = True


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


image = load('image', HERE.parent / 'image.py')
maker = load('maker', HERE.parents[1] / 'system/make-disk.py')
fixtures = load('fixtures', HERE.parents[1] / 'system/tests/make_disk_test.py')


def make(folder, data_blocks=6000):
    """一个完整的系统盘。数据卷很稀疏：开头 3 块、中间几段和最后一块有内容，中间一段是写了零的块。"""
    data = bytearray(data_blocks * BLOCK)
    source = random.Random(5)
    for start, count in ((0, 3), (1000, 2), (2047, 3), (4000, 1), (data_blocks - 1, 1)):
        data[start * BLOCK:(start + count) * BLOCK] = source.randbytes(count * BLOCK)
    data[32:48] = struct.pack('<4sIQ', b'NXSB', BLOCK, data_blocks)
    first, second = fixtures.container(300, 1), fixtures.container(280, 2)
    (folder / 'root.img').write_bytes(first + second)
    (folder / 'data.img').write_bytes(data)
    with open(folder / 'root.img', 'rb') as f, open(folder / 'disk.img', 'wb') as disk, redirect_stdout(io.StringIO()):
        maker.make(f, fixtures.windows(('OS', first), ('SystemOS', second)), disk)
    with redirect_stdout(io.StringIO()):
        maker.add_data(str(folder / 'disk.img'), str(folder / 'data.img'))
    return bytes(data)


class Image(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.d = Path(folder.name)
        self.data, self.disk = make(self.d), self.d / 'disk.img'
        self.addCleanup(setattr, os, 'lseek', os.lseek)
        self.addCleanup(setattr, os, 'pread', os.pread)

    def check(self, *labels):
        with redirect_stdout(io.StringIO()) as out, redirect_stderr(io.StringIO()):
            image.check(str(self.disk), self.d, labels or ('ipados-os', 'ipados-systemos', 'ipados-hashes', 'ipados-data'))
        return out.getvalue()

    def pack(self):
        self.check('ipados-data')
        runs = [tuple(map(int, line.split())) for line in (self.d / 'runs').read_text().splitlines()]
        packed, out = io.BytesIO((self.d / 'data.bin').read_bytes()), bytearray(len(self.data))
        for start, count in runs:
            out[start * BLOCK:(start + count) * BLOCK] = packed.read(count * BLOCK)
        self.assertEqual(packed.read(), b'')
        self.assertEqual(bytes(out[:BLOCK]), bytes(BLOCK), '第 0 块要单独存放')
        out[:BLOCK] = (self.d / 'head.bin').read_bytes()
        return bytes(out), runs

    def at(self, label):
        return image.Disk(str(self.disk)).part(label)[0] * BLOCK

    def damage(self, at, data=b'\x99'):
        with open(self.disk, 'r+b') as f:
            f.seek(at)
            f.write(data)

    def test_complete(self):
        lines = [line.split() for line in self.check().splitlines()]
        lines, versions = lines[:-3], lines[-3:]
        self.assertEqual([line[0] for line in lines], ['ipados-os', 'ipados-systemos', 'ipados-hashes', 'ipados-data'])
        # ipados-hashes 只写 8 块校验数据，平板上还要有 65 块放别的
        self.assertEqual([line[2:4] for line in lines], [['300', '300'], ['280', '280'], ['8', '73'], ['6000', '6000']])
        # 分区的摘要不包括第 0 块，它的摘要另外列出
        for label, _, blocks, _, whole, head in lines[:3]:
            content = self.disk.read_bytes()[self.at(label):][:int(blocks) * BLOCK]
            self.assertEqual((whole, head), (hashlib.sha256(bytes(BLOCK) + content[BLOCK:]).hexdigest(), hashlib.sha256(content[:BLOCK]).hexdigest()))
        self.assertEqual(versions, [['version', line[0], line[5]] for line in lines[:3]])
        self.assertEqual([line.split() for line in self.check('ipados-data').splitlines()[-3:]], versions)      # 只写数据卷时也有
        self.assertEqual(lines[3][4:], ['-', '-'])
        self.assertEqual(self.pack(), (self.data, [(1, 2), (1000, 2), (2047, 3), (4000, 1), (5999, 1)]))

    def test_written_zeros(self):
        # 写过零的块不是空洞，也不算有内容
        self.assertLess(os.stat(self.disk).st_blocks * 512, os.stat(self.disk).st_size // 2)
        self.damage(self.at('ipados-data') + 500 * BLOCK, bytes(100 * BLOCK))
        self.assertEqual(self.pack()[0], self.data)

    def test_seek_error_is_not_the_end(self):
        real, calls = os.lseek, []

        def broken(file, at, how):
            if how == os.SEEK_DATA:
                calls.append(at)
                if len(calls) == 2:
                    raise OSError(errno.EIO, 'I/O error')
            return real(file, at, how)
        os.lseek = broken
        with self.assertRaises(OSError):
            self.pack()

    def test_missed_content_is_noticed(self):
        # 文件系统说后面没有数据了，其实还有
        real = os.lseek

        def broken(file, at, how):
            if how == os.SEEK_DATA and at > self.at('ipados-data') + 100 * BLOCK:
                raise OSError(errno.ENXIO, 'no data')
            return real(file, at, how)
        os.lseek = broken
        with self.assertRaises(SystemExit):
            self.pack()

    def test_short_reads(self):
        real = os.pread
        os.pread = lambda file, size, at: real(file, min(size, 5000), at)       # 一次给得少，但能读完
        self.assertEqual(self.pack()[0], self.data)
        end = self.at('ipados-data') + 3000 * BLOCK
        os.pread = lambda file, size, at: real(file, min(size, end - at), at) if at < end else b''
        with self.assertRaises(SystemExit):
            self.pack()

    def test_changed_while_reading(self):
        """读到一半有人改了系统盘，无论改的地方读过没有，都不能用；换成另一个文件也一样。"""
        whole, real, data = self.disk.read_bytes(), os.pread, self.at('ipados-data')
        for block in (0, 1, 500, 4000):
            for when in (1, 10, 25):
                self.disk.write_bytes(whole)
                calls = []

                def changing(file, size, at):
                    calls.append(at)
                    if len(calls) == when:
                        self.damage(data + block * BLOCK + 60)
                    return real(file, size, at)
                os.pread = changing
                with self.subTest(block=block, when=when), self.assertRaises(SystemExit):
                    self.check()
                self.assertGreater(len(calls), when)
        self.disk.write_bytes(whole)
        calls = []

        def replaced(file, size, at):
            calls.append(at)
            if len(calls) == 20:
                (self.d / 'other.img').write_bytes(bytes(len(whole)))
                os.replace(self.d / 'other.img', self.disk)
            return real(file, size, at)
        os.pread = replaced
        with self.assertRaises(SystemExit):
            self.check()

    def test_damaged_disk(self):
        whole = self.disk.read_bytes()
        cases = {'系统分区里错一个字节': lambda: self.damage(self.at('ipados-os') + 200 * BLOCK + 7),
                 '校验数据错一个字节': lambda: self.damage(self.at('ipados-hashes') + 2 * BLOCK),
                 '数据卷的容器比分区大': lambda: self.damage(self.at('ipados-data') + 40, struct.pack('<Q', 6001)),
                 '数据卷不是 APFS': lambda: self.damage(self.at('ipados-data') + 32, b'XXXX'),
                 '少了最后一块': lambda: os.truncate(self.disk, len(whole) - BLOCK),
                 '少了一半': lambda: os.truncate(self.disk, len(whole) // 2),
                 '少了结尾，又补成原来的长度': lambda: (os.truncate(self.disk, len(whole) // 2), os.truncate(self.disk, len(whole)))}
        for label, damage in cases.items():
            with self.subTest(label):
                self.disk.write_bytes(whole)
                self.check()
                damage()
                with self.assertRaises(SystemExit):
                    self.check()

    def test_size_of_the_hash_partition(self):
        """校验数据后面有没有空块、有多少都可以，但必须全为 0，也不能比校验数据小。"""
        whole, at = self.disk.read_bytes(), self.at('ipados-hashes')
        last = len(whole) // BLOCK - 1

        def resize(blocks):
            entries = bytearray(whole[2 * BLOCK:6 * BLOCK])
            index = next(i for i in range(0, len(entries), 128) if struct.unpack_from('<Q', entries, i + 32)[0] * BLOCK == at)
            struct.pack_into('<Q', entries, index + 40, at // BLOCK + blocks - 1)
            self.disk.write_bytes(whole)
            with open(self.disk, 'r+b') as f:
                used = b''.join(entries[i:i + 128] for i in range(0, len(entries), 128) if any(entries[i:i + 16]))
                maker.write_table(f, used, last + 1)

        for blocks in (8, 9, 73, 200):
            resize(blocks)
            self.assertEqual(self.check('ipados-hashes').split()[2:4], ['8', '73'], blocks)
        for blocks in (1, 7):
            resize(blocks)
            with self.assertRaises(SystemExit):
                self.check('ipados-hashes')
        for block in (8, 72):
            resize(73)
            self.damage(at + block * BLOCK + 100)
            with self.assertRaises(SystemExit):
                self.check('ipados-hashes')

    def test_unknown_partition(self):
        with self.assertRaises(SystemExit):
            self.check('ipados-other')


if __name__ == '__main__':
    unittest.main(warnings='ignore')
