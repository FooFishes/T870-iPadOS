#!/usr/bin/env python3
"""plan.py 的测试，由 run.sh 运行。分区表和超级块都是现做的，不含真机数据。"""
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path

PLAN = Path(__file__).resolve().parents[1] / 'plan.py'
BLOCK, SEGMENT = 4096, 512
LINUX = uuid.UUID('0FC63DAF-8483-4772-8E79-3D69D8477DE4')
SYSTEM = 1483776 + 806400 + 18432      # 三个系统分区按 512 块对齐后的大小
GIB = 1 << 18


def crc_header(this, other, table_at, table, first, last):
    body = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, 0, 0, this, other, first, last, uuid.UUID(int=1).bytes_le, table_at, 40, 128, zlib.crc32(table[:40 * 128]))
    return (body[:16] + struct.pack('<I', zlib.crc32(body)) + body[20:]).ljust(BLOCK, b'\0')


def disk(directory, userdata, parts=(('boot', 256, 1023), ('misc', 1024, 1535)), at=2048, first=6, filesystem=None):
    """userdata 从第 at 块起，占 userdata 块，一直到可用范围的末尾。"""
    end = at + userdata - 1
    last = end + 5
    table = b''.join(LINUX.bytes_le + uuid.UUID(int=n + 5).bytes_le + struct.pack('<QQQ', a, b, 0) + name.encode('utf-16-le').ljust(72, b'\0')
                     for n, (name, a, b) in enumerate((*parts, ('userdata', at, end)))).ljust(4 * BLOCK, b'\0')
    (directory / 'primary.before').write_bytes(bytes(BLOCK) + crc_header(1, last, 2, table, first, end) + table)
    (directory / 'backup.before').write_bytes(table + crc_header(last, 1, last - 4, table, first, end))
    body = bytearray(3072)
    struct.pack_into('<I', body, 0, 0xF2F52010)
    struct.pack_into('<III', body, 16, 12, 9, 1)
    struct.pack_into('<Q', body, 36, filesystem or userdata)
    (directory / 'super.before').write_bytes((bytes(1024) + body) * 2)
    return at, end


def spans(directory):
    table = (directory / 'primary.after').read_bytes()[2 * BLOCK:]
    assert table == (directory / 'backup.after').read_bytes()[:4 * BLOCK]
    return {e[56:].decode('utf-16-le').rstrip('\0'): struct.unpack_from('<QQ', e, 32)
            for e in (table[i:i + 128] for i in range(0, 40 * 128, 128)) if e[:16] != bytes(16)}


class Plan(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.directory = Path(folder.name)

    def run_plan(self, *arguments):
        return subprocess.run([sys.executable, '-B', PLAN, self.directory, *arguments], capture_output=True, text=True)

    def refused(self, *arguments):
        before = {p.name: p.read_bytes() for p in self.directory.iterdir()}
        result = self.run_plan(*arguments)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertEqual({p.name: p.read_bytes() for p in self.directory.iterdir()}, before, '失败时不应当改动任何文件')

    def test_normal(self):
        at, end = disk(self.directory, SYSTEM + 10 * GIB + 40000, filesystem=SYSTEM + 10 * GIB + 40000 - 7)
        result = self.run_plan('--data-gib', '10')
        self.assertEqual(result.returncode, 0, result.stderr)
        found = spans(self.directory)
        self.assertEqual(found['ipados-data'][1] - found['ipados-data'][0] + 1, 10 * GIB)
        self.assertEqual(found['ipados-os'][0], found['userdata'][1] + 1)
        self.assertEqual((found['boot'], found['misc'], found['userdata'][0]), ((256, 1023), (1024, 1535), at))
        self.assertLessEqual(found['ipados-data'][1], end)
        values = dict(line.split('=') for line in (self.directory / 'plan.env').read_text().split())
        self.assertEqual(int(values['USER_AT']), at)
        self.assertLessEqual(int(values['EXPECTED']), int(values['LIMIT']))

    def test_size_must_be_positive(self):
        disk(self.directory, SYSTEM + 10 * GIB + 40000)
        self.assertEqual(self.run_plan('--data-gib', '9').returncode, 0)     # 失败时要保留的旧方案
        for size in ('0', '-1', '-9', 'x', '1.5'):
            with self.subTest(size):
                self.refused(f'--data-gib={size}')

    def test_just_fits(self):
        # userdata 缩小后至少留两段：正好两段时可以，少一段就放不下
        needed = SYSTEM + 3 * GIB
        disk(self.directory, needed + 2 * SEGMENT)
        self.assertEqual(self.run_plan('--data-gib', '3').returncode, 0)
        self.assertEqual(spans(self.directory)['userdata'], (2048, 2048 + 2 * SEGMENT - 1))
        self.refused('--data-gib', '4')
        disk(self.directory, needed + SEGMENT)
        self.refused('--data-gib', '3')
        self.refused('--data-gib', '100000000000000')

    def test_existing_partitions_must_be_valid(self):
        for parts in ([('boot', 1023, 256)], [('boot', 2, 100)], [('boot', 256, 1023), ('misc', 1000, 1100)]):
            with self.subTest(parts):
                disk(self.directory, SYSTEM + 10 * GIB, parts)
                self.refused('--data-gib', '5')


if __name__ == '__main__':
    unittest.main()
