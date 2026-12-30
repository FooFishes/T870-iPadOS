#!/usr/bin/env python3
"""make-disk.py 的测试：python3 make_disk_test.py [另一份 make-disk.py]。镜像都是现做的，只有几 MB。"""
import hashlib
import json
import os
import random
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path

TOOL = Path(sys.argv.pop(1) if len(sys.argv) > 1 and sys.argv[1].endswith('.py') and __name__ == '__main__' else Path(__file__).resolve().parents[1] / 'make-disk.py')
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


def wrapped(content, first=40, sectors=None, usable=None, damage=None):
    """外面带一层 512 字节扇区的 GPT，与 Apple 的 OS 镜像一样。sectors 是分区的扇区数，usable 是可用范围的最后一个扇区；
    damage 是算好校验和以后要改掉的字节。"""
    sectors = len(content) // 512 if sectors is None else sectors
    last = first + sectors - 1
    entries = (APFS.bytes_le + uuid.UUID(int=1).bytes_le + struct.pack('<QQQ', first, last, 0)).ljust(4 * 128, b'\0')
    body = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, 0, 0, 1, last + 34, 34, last if usable is None else usable, uuid.UUID(int=2).bytes_le,
                       2, 4, 128, zlib.crc32(entries))
    head = bytearray(first * 512)
    head[512:604] = body[:16] + struct.pack('<I', zlib.crc32(body)) + body[20:]
    head[1024:1024 + len(entries)] = entries
    if damage is not None:
        head[damage] ^= 1
    return bytes(head) + content


def windows(*parts):
    """描述文件的内容：名称和各段的位置、摘要。"""
    at, out = 0, []
    for name, data in parts:
        out.append({'name': name, 'offset': at, 'size': len(data), 'sha256': hashlib.sha256(data).hexdigest()})
        at += len(data)
    return out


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
        self.source(first, second)

    def source(self, first, second, report=None):
        (self.d / 'root.img').write_bytes(first + second)
        (self.d / 'root.json').write_text(json.dumps({'windows': report or windows(('OS', first), ('SystemOS', second))}))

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

    def test_temporary_file_of_somebody_else(self):
        self.make()
        (self.d / 'disk.img.part77').write_bytes(b'mine')
        before = {p.name: p.read_bytes() for p in self.d.iterdir()}
        code = 'import os, runpy, sys; os.getpid = lambda: 77; sys.argv = sys.argv[1:]; runpy.run_path(sys.argv[0], run_name="__main__")'
        result = subprocess.run([sys.executable, '-B', '-c', code, TOOL, *(self.d / n for n in ('root.img', 'root.json', 'disk.img'))], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual({p.name: p.read_bytes() for p in self.d.iterdir()}, before)

    def test_outer_table(self):
        """外层的 GPT 要自己完整，分区要在镜像里，容器要在分区里。"""
        cases = {'分区只有一个块，容器有很多块': wrapped(self.os, sectors=8), '分区少一个扇区': wrapped(self.os, sectors=300 * 8 - 1),
                 '分区超出镜像': wrapped(self.os, sectors=300 * 8 + 1), '分区超出可用范围': wrapped(self.os, usable=40 + 300 * 8 - 2),
                 '起点在可用范围之前': wrapped(self.os, first=33), '没有扇区': wrapped(self.os, sectors=0),
                 '表头错一位': wrapped(self.os, damage=512 + 72), '分区表错一位': wrapped(self.os, damage=1024 + 40)}
        for label, first in cases.items():
            with self.subTest(label):
                self.source(first, self.system)
                self.refused('root.img', 'root.json', 'disk.img')
        self.source(wrapped(self.os), self.system)
        self.make()
        for label, data in cases.items():
            if label != '分区超出镜像':
                data += bytes(BLOCK)      # 文件足够长，只有分区表说明得了问题
            with self.subTest(f'数据卷：{label}'):
                (self.d / 'data.img').write_bytes(data)
                self.refused('--data', 'disk.img', 'data.img')

    def test_source_digest(self):
        first, second = wrapped(self.os), wrapped(self.system)
        good = windows(('OS', first), ('SystemOS', second))
        damaged = bytearray(second)
        damaged[200 * BLOCK] ^= 1
        self.source(first, bytes(damaged), good)
        self.refused('root.img', 'root.json', 'disk.img')
        self.source(first, second, [good[0], {k: v for k, v in good[1].items() if k != 'sha256'}])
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
