#!/usr/bin/env python3
"""shots.py 的测试：python3 shots_test.py，在 WSL 里运行。平板是一个普通文件，脚本交给本机的 sh 执行，不连接任何设备。"""
import contextlib
import hashlib
import importlib.util
import io
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path

SCRIPT = Path(sys.argv.pop(1) if len(sys.argv) > 1 and sys.argv[1].endswith('.py') else Path(__file__).resolve().parents[1] / 'shots.py')
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'system'))
import apfs  # noqa: E402

BLOCK = 4096
REAL_DD = shutil.which('dd')
AREA = 6       # 检查点区从第 1 块起的块数
CHECKPOINT = 40


def superblock(serial):
    """容器的超级块，只填 shots.py 用到的几项。"""
    block = bytearray(BLOCK)
    struct.pack_into('<Q', block, 16, serial)
    block[32:36] = b'NXSB'
    struct.pack_into('<I', block, 36, BLOCK)
    struct.pack_into('<IIQ', block, 104, AREA, 0, 1)
    if hasattr(apfs, 'checksum'):
        block[:8] = apfs.checksum(block)
    return bytes(block)


def listed(serial):
    return f'checkpoint {serial} {hashlib.sha256(superblock(serial)).hexdigest()}'


class Volume:
    """只有根目录的卷：文件名 -> (大小, [起始块, 块数, …])。"""
    files, image, top = {}, b'', superblock(CHECKPOINT)

    def __init__(self, _):
        pass

    def children(self, _):
        return [(name, name) for name in self.files]

    def inode(self, name):
        return {'private': name, 'size': self.files[name][0]}

    def records(self, name, _):
        extents = self.files[name][1]
        return [(b'', struct.pack('<QQ', count * BLOCK, block)) for block, count in zip(extents[::2], extents[1::2])]

    def read(self, block):
        return self.image[block * BLOCK:(block + 1) * BLOCK]

    def content(self, info):
        extents = self.files[info['private']][1]
        parts = [self.image[b * BLOCK:(b + c) * BLOCK] if b else bytes(c * BLOCK) for b, c in zip(extents[::2], extents[1::2])]
        return b''.join(parts)[:info['size']]


class Shots(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.d = Path(folder.name)
        (self.d / 'bin').mkdir()
        (self.d / 'tmp').mkdir()
        spec = importlib.util.spec_from_file_location('shots', SCRIPT)
        self.m = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.m)
        self.m.DEVICE, self.m.pad, self.pulls = str(self.d / 'disk'), self.pad, 0
        area = [superblock(n) for n in (CHECKPOINT - 1, CHECKPOINT, CHECKPOINT - 3)]
        self.disk = superblock(7) + b''.join(b.ljust(2 * BLOCK, b'\0') for b in area) + random.Random(1).randbytes((399 - AREA) * BLOCK)
        (self.d / 'disk').write_bytes(self.disk)
        Volume.image = self.disk
        self.m.apfs = sys.modules['apfs'] = types.SimpleNamespace(**{**vars(apfs), 'Volume': Volume})
        self.m.reports = lambda *_: []
        self.before_pull, self.broken = None, False

    def pad(self, action, *arguments, input=None):
        if action == 'pull':
            if self.before_pull:
                step, self.before_pull = self.before_pull, None
                step()
            if (self.d / arguments[0].lstrip('/')).exists():
                shutil.copy(self.d / arguments[0].lstrip('/'), arguments[1])
            if self.broken:
                Path(arguments[1]).write_bytes(b'broken')
            return None
        script = re.sub(r' /tmp(?=[/ ])', f' {self.d / "tmp"}', input.decode())
        script = "alias r='fc -e -' history='fc -l'\n" + script   # 平板的 mksh 自带这些别名
        return subprocess.run(['sh'], input=script.encode(), capture_output=True, env={**os.environ, 'PATH': f'{self.d / "bin"}:{os.environ["PATH"]}'})

    def fake_dd(self, body):
        (self.d / 'bin/dd').write_text(f'#!/bin/bash\n{body}\nexec {REAL_DD} "$@"\n')
        (self.d / 'bin/dd').chmod(0o755)

    def fetch(self, *lines, serial=CHECKPOINT, out='out'):
        (self.d / 'list').write_text('\n'.join([listed(serial), *lines]) + '\n')
        code = 0
        with contextlib.redirect_stderr(io.StringIO()):
            try:
                self.m.fetch(self.d / 'list', self.d / out)
            except SystemExit as error:
                code = error.code
        return code, {p.name: p.read_bytes() for p in (self.d / out).iterdir() if p.is_file()}

    def part(self, *extents, size=None):
        return b''.join(self.disk[b * BLOCK:(b + c) * BLOCK] if b else bytes(c * BLOCK) for b, c in zip(extents[::2], extents[1::2]))[:size]

    A, B, C = 'gts7l-health.txt 9000 10 2 50 1', 'gts7l-last.txt 4096 80 1', 'x.ips 20000 100 5'

    def test_fetch(self):
        code, files = self.fetch(self.A, self.B, self.C)
        self.assertEqual((code, files), (0, {'gts7l-health.txt': self.part(10, 2, 50, 1, size=9000), 'gts7l-last.txt': self.part(80, 1), 'x.ips': self.part(100, 5, size=20000)}))
        self.assertEqual(list((self.d / 'tmp').iterdir()), [])

    def test_two_at_the_same_time(self):
        """另一次取回在这一次压缩完、还没有拉到电脑时进行，两边又存到同一个文件夹。"""
        other = []
        self.before_pull = lambda: other.append(self.fetch(self.B))
        code, files = self.fetch(self.A)
        self.assertEqual((code, other[0][0]), (0, 0))
        self.assertEqual(files, {'gts7l-health.txt': self.part(10, 2, 50, 1, size=9000), 'gts7l-last.txt': self.part(80, 1)})
        self.assertEqual(list((self.d / 'tmp').iterdir()), [])

    def test_only_own_files_are_removed(self):
        (self.d / 'out').mkdir()
        for path in (self.d / 'tmp/shots.gz', self.d / 'out/shots.gz'):
            path.write_bytes(b'mine')
        self.assertEqual(self.fetch(self.A)[0], 0)
        self.broken = True
        self.assertTrue(self.fetch(self.B)[0])
        self.assertEqual([p.read_bytes() for p in (*(self.d / 'tmp').iterdir(), *(self.d / 'out').glob('shots*'))], [b'mine'] * 2)

    def test_volume_changed(self):
        """做好清单之后，或者读到一半时，卷有了新的检查点：文件的位置可能已经不同，不能保存。"""
        self.assertEqual(self.fetch(self.A, serial=CHECKPOINT - 1)[1], {})
        (self.d / 'new').write_bytes(superblock(CHECKPOINT + 1))
        self.fake_dd(f'for a; do [ "$a" != skip=80 ] || {REAL_DD} if={self.d / "new"} of={self.d / "disk"} bs={BLOCK} seek=5 conv=notrunc 2> /dev/null; done')
        code, files = self.fetch(self.A, self.B)
        self.assertTrue(code)
        self.assertEqual(files, {})
        self.assertEqual(self.fetch(self.A, serial=CHECKPOINT + 1)[0], 0)

    def test_list_without_checkpoint(self):
        (self.d / 'list').write_text(self.B + '\n')           # 以前做的清单
        with contextlib.redirect_stderr(io.StringIO()) as text:
            self.m.fetch(self.d / 'list', self.d / 'out')
        self.assertIn('没有卷的状态', text.getvalue())
        self.assertEqual((self.d / 'out/gts7l-last.txt').read_bytes(), self.part(80, 1))

    def test_hole_in_a_file(self):
        code, files = self.fetch('gts7l-health.txt 16384 10 1 0 2 20 1')       # 起始块 0 是空洞，不是磁盘的第 0 块
        self.assertEqual((code, files['gts7l-health.txt']), (0, self.part(10, 1, 0, 2, 20, 1)))

    def test_unreadable_file(self):
        """中间一个文件读错：它不能保存，后面的也不能错位。"""
        for body in ('for a; do [ "$a" != skip=80 ] || exit 1; done',                                                     # 没有输出
                     f'for a; do [ "$a" != skip=80 ] || {{ {REAL_DD} if=/dev/zero bs=100 count=3 2> /dev/null; exit 1; }}; done',   # 读到一半
                     f'for a; do [ "$a" != skip=80 ] || {{ {REAL_DD} if=/dev/zero bs=4096 count=0; exit 0; }}; done'):    # 少读却说成功
            with self.subTest(body[:60]):
                self.fake_dd(body)
                code, files = self.fetch(self.A, self.B, self.C)
                self.assertTrue(code)
                self.assertEqual(files, {'gts7l-health.txt': self.part(10, 2, 50, 1, size=9000), 'x.ips': self.part(100, 5, size=20000)})
                shutil.rmtree(self.d / 'out')

    def test_beyond_the_device(self):
        code, files = self.fetch(self.A, 'gts7l-last.txt 8192 399 2')
        self.assertTrue(code)
        self.assertEqual(list(files), ['gts7l-health.txt'])

    def test_listing_is_too_short(self):
        code, files = self.fetch('gts7l-last.txt 9000 80 1', self.C)
        self.assertTrue(code)
        self.assertEqual(files, {'x.ips': self.part(100, 5, size=20000)})

    def extract(self):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.m.extract(self.d / 'image', self.d / 'out')
        return out.getvalue().split('\n')[:-1], {p.name: p.read_bytes() for p in (self.d / 'out').iterdir()}

    def test_extract(self):
        Volume.files = {'gts7l-health.txt': (9000, [10, 2, 50, 1]), 'gts7l-last.txt': (30 * BLOCK, [100, 30]), 'other': (5, [1, 1])}
        lines, files = self.extract()
        self.assertEqual((lines, sorted(files)), ([], ['gts7l-health.txt', 'gts7l-last.txt']))
        # 任何一块没有取回，都要从平板再读，不能当成完整的保存
        for block in (100, 101, 115, 128, 129):
            with self.subTest(block):
                shutil.rmtree(self.d / 'out')
                Volume.image = self.disk[:block * BLOCK] + bytes(BLOCK) + self.disk[(block + 1) * BLOCK:]
                lines, files = self.extract()
                self.assertEqual((lines, list(files)), ([listed(CHECKPOINT), f'gts7l-last.txt {30 * BLOCK} 100 30'], ['gts7l-health.txt']))

    def test_extract_reserved_space(self):
        """文件末尾之后预留的块和文件自己的空洞是 0，不影响。"""
        Volume.files = {'gts7l-health.txt': (3 * BLOCK - 5, [10, 1, 0, 1, 50, 9])}
        Volume.image = self.disk[:51 * BLOCK] + bytes(100 * BLOCK)
        lines, files = self.extract()
        self.assertEqual((lines, files), ([], {'gts7l-health.txt': self.part(10, 1, 0, 1, 50, 1, size=3 * BLOCK - 5)}))


if __name__ == '__main__':
    unittest.main()
