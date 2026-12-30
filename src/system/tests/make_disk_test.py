#!/usr/bin/env python3
"""make-disk.py 的测试：python3 make_disk_test.py。镜像都是现做的，只有几 MB。"""
import json
import os
import random
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
from pathlib import Path

TOOL = Path(__file__).resolve().parents[1] / 'make-disk.py'
BLOCK = 4096
APFS = uuid.UUID('7C3457EF-0000-11AA-AA11-00306543ECAC')


def container(blocks, seed=1):
    """一个只有第 0 块头部有意义的 APFS 容器，其余是随机内容，中间留一段空洞。"""
    source = random.Random(seed)
    data = bytearray(source.randbytes(blocks * BLOCK))
    data[32:48] = struct.pack('<4sIQ', b'NXSB', BLOCK, blocks)
    if blocks > 8:
        data[4 * BLOCK:6 * BLOCK] = bytes(2 * BLOCK)
    return bytes(data)


def wrapped(content, first=40):
    """外面带一层 512 字节扇区的 GPT，与 Apple 的 OS 镜像一样。"""
    head = bytearray(first * 512)
    head[512:520] = b'EFI PART'
    struct.pack_into('<Q', head, 512 + 72, 2)
    head[1024:1040] = APFS.bytes_le
    struct.pack_into('<QQ', head, 1024 + 32, first, first + len(content) // 512 - 1)
    return bytes(head) + content


def partitions(path):
    data = path.read_bytes()
    found = {}
    for i in range(2 * BLOCK, 6 * BLOCK, 128):
        if any(data[i:i + 16]):
            first, last = struct.unpack_from('<QQ', data, i + 32)
            found[data[i + 56:i + 128].decode('utf-16-le').rstrip('\0')] = data[first * BLOCK:(last + 1) * BLOCK]
    end = len(data) // BLOCK - 1
    assert len(data) % BLOCK == 0 and data[end * BLOCK:end * BLOCK + 8] == b'EFI PART' and data[(end - 4) * BLOCK:end * BLOCK] == data[2 * BLOCK:6 * BLOCK]
    return found


class MakeDisk(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.d = Path(folder.name)
        self.os, self.system = container(300, 1), container(280, 2)
        first, second = wrapped(self.os), wrapped(self.system)
        (self.d / 'root.img').write_bytes(first + second)
        (self.d / 'root.json').write_text(json.dumps({'windows': [
            {'name': 'OS', 'offset': 0, 'size': len(first)}, {'name': 'SystemOS', 'offset': len(first), 'size': len(second)}]}))

    def run_tool(self, *arguments):
        return subprocess.run([sys.executable, '-B', TOOL, *(self.d / a if not a.startswith('--') else a for a in arguments)], capture_output=True, text=True)

    def refused(self, *arguments):
        before = {p.name: p.read_bytes() for p in self.d.iterdir()}
        result = self.run_tool(*arguments)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertEqual({p.name: p.read_bytes() for p in self.d.iterdir()}, before, '失败时不应当改动任何文件')

    def make(self):
        result = self.run_tool('root.img', 'root.json', 'disk.img')
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_normal(self):
        self.make()
        found = partitions(self.d / 'disk.img')
        self.assertEqual((found['ipados-os'], found['ipados-systemos']), (self.os, self.system))
        hashes = found['ipados-hashes']         # 每个系统分区是 1 块目录加 3 块摘要，后面留出 65 块
        self.assertEqual((len(hashes) // BLOCK, any(hashes[8 * BLOCK:]), any(hashes[7 * BLOCK:8 * BLOCK])), (8 + 65, False, True))
        self.assertEqual(sorted(p.name for p in self.d.iterdir()), ['disk.img', 'root.img', 'root.json'])

    def test_output_is_an_input(self):
        (self.d / 'link').symlink_to('root.img')
        os.link(self.d / 'root.img', self.d / 'hard')
        for output in ('root.img', 'root.json', 'link', 'hard', './root.img'):
            with self.subTest(output):
                self.refused('root.img', 'root.json', output)

    def test_failure_keeps_the_old_disk(self):
        self.make()
        whole = (self.d / 'root.img').read_bytes()
        for damaged in (whole[:-BLOCK], whole[:-1], whole[:len(whole) // 2], bytes(BLOCK), b''):
            with self.subTest(len(damaged)):
                (self.d / 'root.img').write_bytes(damaged)
                self.refused('root.img', 'root.json', 'disk.img')

    def test_data(self):
        self.make()
        data = container(700, 3)
        for source in (data, wrapped(data), wrapped(data) + bytes(100000)):     # 带外层 GPT 时取里面的容器
            (self.d / 'data.img').write_bytes(source)
            result = self.run_tool('--data', 'disk.img', 'data.img')
            self.assertEqual(result.returncode, 0, result.stderr)
            found = partitions(self.d / 'disk.img')
            self.assertEqual((found['ipados-data'], found['ipados-os'], found['ipados-systemos']), (data, self.os, self.system))
            self.assertEqual((len(found['ipados-hashes']) // BLOCK, any(found['ipados-hashes'][8 * BLOCK:])), (8 + 65, False))

    def test_data_must_be_complete(self):
        self.make()
        for source in (container(4)[:BLOCK], container(700)[:-1], wrapped(container(700))[:-512], b'', bytes(8 * BLOCK)):
            with self.subTest(len(source)):
                (self.d / 'data.img').write_bytes(source)
                self.refused('--data', 'disk.img', 'data.img')
        self.refused('--data', 'disk.img', 'disk.img')

    def test_interrupted_data_leaves_a_valid_disk(self):
        self.make()
        plain = (self.d / 'disk.img').read_bytes()
        (self.d / 'data.img').write_bytes(container(700))
        # 复制到一半时读错：换掉模块里的 read
        code = ('import importlib.util, sys\n'
                'spec = importlib.util.spec_from_file_location("disk", sys.argv[1]); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)\n'
                'real = m.read\n'
                'def read(image, offset, size):\n'
                '    if size > 100000 and offset: raise OSError(5, "I/O error")\n'
                '    return real(image, offset, size)\n'
                'm.read = read; m.add_data(sys.argv[2], sys.argv[3])\n')
        result = subprocess.run([sys.executable, '-B', '-c', code, TOOL, self.d / 'disk.img', self.d / 'data.img'], capture_output=True, text=True)
        self.assertIn('I/O error', result.stderr)
        self.assertEqual(partitions(self.d / 'disk.img').keys(), {'ipados-os', 'ipados-systemos', 'ipados-hashes'})
        self.assertEqual(self.run_tool('--data', 'disk.img', 'data.img').returncode, 0)
        self.assertEqual(partitions(self.d / 'disk.img')['ipados-data'], container(700))
        self.assertEqual(partitions(self.d / 'disk.img')['ipados-os'], plain[256 * BLOCK:556 * BLOCK])


if __name__ == '__main__':
    unittest.main()
