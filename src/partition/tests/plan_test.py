#!/usr/bin/env python3
"""plan.py 的测试，由 run.sh 运行。分区表和超级块都是现做的，不含真机数据。用法：plan_test.py [另一份 plan.py]"""
import hashlib
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path

PLAN = Path(sys.argv.pop(1) if len(sys.argv) > 1 and sys.argv[1].endswith('.py') and __name__ == '__main__' else Path(__file__).resolve().parents[1] / 'plan.py')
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


def plans(directory):
    """已经发布的方案。"""
    return {p.parent for p in directory.rglob('plan.env')}


def spans(plan):
    table = (plan / 'primary.after').read_bytes()[2 * BLOCK:]
    assert table == (plan / 'backup.after').read_bytes()[:4 * BLOCK], '主表和备表来自不同的方案'
    return {e[56:].decode('utf-16-le').rstrip('\0'): struct.unpack_from('<QQ', e, 32)
            for e in (table[i:i + 128] for i in range(0, 40 * 128, 128)) if e[:16] != bytes(16)}


class Plan(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.directory = Path(folder.name)

    def files(self):
        return {str(p.relative_to(self.directory)): p.read_bytes() for p in self.directory.rglob('*') if p.is_file()}

    def run_plan(self, *arguments):
        return subprocess.run([sys.executable, '-B', PLAN, self.directory, *arguments], capture_output=True, text=True)

    def plan(self, *arguments):
        """应当成功，返回新的方案目录。"""
        before = plans(self.directory)
        result = self.run_plan(*arguments)
        self.assertEqual(result.returncode, 0, result.stderr)
        new, = plans(self.directory) - before
        return new

    def refused(self, *arguments):
        before = self.files()
        result = self.run_plan(*arguments)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertEqual(self.files(), before, '失败时不应当改动任何文件')

    def consistent(self, plan):
        """分区表和 plan.env 说的是同一个 userdata。"""
        values = dict(line.split('=') for line in (plan / 'plan.env').read_text().split())
        first, last = spans(plan)['userdata']
        return (int(values['USER_AT']), int(values['LIMIT'])) == (first, last - first + 1)

    def test_normal(self):
        userdata = SYSTEM + 10 * GIB + 40000
        at, end = disk(self.directory, userdata, filesystem=userdata - 7)
        plan = self.plan('--data-gib', '10', '--host')
        found = spans(plan)
        self.assertEqual(found['ipados-data'][1] - found['ipados-data'][0] + 1, 10 * GIB)
        self.assertEqual(found['ipados-os'][0], found['userdata'][1] + 1)
        self.assertEqual((found['boot'], found['misc'], found['userdata'][0]), ((256, 1023), (1024, 1535), at))
        self.assertLessEqual(found['ipados-data'][1], end)
        values = dict(line.split('=') for line in (plan / 'plan.env').read_text().split())
        self.assertEqual(int(values['USER_AT']), at)
        self.assertLessEqual(int(values['EXPECTED']), int(values['LIMIT']))
        # 目录里是平板需要的全部文件，清单齐全；layout 重新算出来的结果相同
        listed = dict(reversed(line.split('  ')) for line in (plan / 'SHA256SUMS').read_text().splitlines())
        self.assertEqual(listed, {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in plan.iterdir() if p.name != 'SHA256SUMS'})
        self.assertEqual(listed.keys(), {f'{a}.{b}' for a in ('primary', 'backup') for b in ('before', 'after')} | {'super.before', 'plan.env', 'on-pad.sh', 'shrink', 'layout'})
        (plan / 'layout').chmod(0o755)
        for state, blocks in (('before', userdata - 7), ('after', int(values['EXPECTED']))):
            for wrong in (0, 1, -1):
                result = subprocess.run([plan / 'layout', state, str(blocks + wrong), values['DISK_BYTES'], str(at * 8), values['USER_BYTES'], *values.values()],
                                        cwd=plan, capture_output=True, text=True)
                self.assertEqual(result.returncode == 0, wrong == 0, result.stdout)

    def test_size_must_be_positive(self):
        disk(self.directory, SYSTEM + 10 * GIB + 40000)
        self.plan('--data-gib', '9')     # 失败时要保留的旧方案
        for size in ('0', '-1', '-9', 'x', '1.5'):
            with self.subTest(size):
                self.refused(f'--data-gib={size}')

    def test_just_fits(self):
        # userdata 缩小后至少留两段：正好两段时可以，少一段就放不下
        needed = SYSTEM + 3 * GIB
        disk(self.directory, needed + 2 * SEGMENT)
        self.assertEqual(spans(self.plan('--data-gib', '3'))['userdata'], (2048, 2048 + 2 * SEGMENT - 1))
        self.refused('--data-gib', '4')
        disk(self.directory, needed + SEGMENT)
        self.refused('--data-gib', '3')
        self.refused('--data-gib', '100000000000000')

    def test_every_plan_is_separate(self):
        disk(self.directory, SYSTEM + 10 * GIB + 40000)
        first = self.plan('--data-gib', '8')
        before = {p: p.read_bytes() for p in first.iterdir()}
        second = self.plan('--data-gib', '9')
        self.assertNotEqual(first, second)
        self.assertEqual({p: p.read_bytes() for p in first.iterdir()}, before)

    def test_failure_never_mixes_plans(self):
        """写文件、同步、改名逐个失败。已有的方案都要前后一致，也不留下写了一半的目录。"""
        disk(self.directory, SYSTEM + 10 * GIB + 40000)
        self.plan('--data-gib', '9')
        code = ('import importlib.util, os, sys\n'
                'spec = importlib.util.spec_from_file_location("plan", sys.argv.pop(1)); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)\n'
                'name, left = sys.argv.pop(1), int(sys.argv.pop(1))\n'
                'real = getattr(os, name)\n'
                'def broken(*a, **k):\n'
                '    global left\n'
                '    left -= 1\n'
                '    if not left: raise OSError(5, "I/O error")\n'
                '    return real(*a, **k)\n'
                'setattr(os, name, broken)\n'
                'm.programs = lambda host: {"shrink": b"", "layout": b""}\n'
                'm.main()\n')
        for name, times in (('replace', 3), ('rename', 1), ('fsync', 11)):
            for n in range(1, times + 1):
                with self.subTest(f'{name} 第 {n} 次'):
                    before = self.files()
                    result = subprocess.run([sys.executable, '-B', '-c', code, PLAN, name, str(n), self.directory, '--data-gib', '8'], capture_output=True, text=True)
                    for plan in plans(self.directory):
                        self.assertTrue(self.consistent(plan), '分区表和参数来自不同的方案')
                    if result.returncode:
                        self.assertEqual(self.files(), before)

    def test_existing_partitions_must_be_valid(self):
        for parts in ([('boot', 1023, 256)], [('boot', 2, 100)], [('boot', 256, 1023), ('misc', 1000, 1100)]):
            with self.subTest(parts):
                disk(self.directory, SYSTEM + 10 * GIB, parts)
                self.refused('--data-gib', '5')


if __name__ == '__main__':
    unittest.main()
