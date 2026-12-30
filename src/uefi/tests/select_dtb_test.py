#!/usr/bin/env python3
"""select-dtb.py 的测试，由 run.sh 运行。boot 镜像和设备树都是现做的。用法：select_dtb_test.py [另一份 select-dtb.py]"""
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOL = Path(sys.argv.pop(1) if len(sys.argv) > 1 and sys.argv[1].endswith('.py') else Path(__file__).resolve().parents[1] / 'select-dtb.py')


def tree(rev, extra=0):
    """只有根节点和 qcom,msm-id 的设备树。"""
    strings = b'compatible\0qcom,msm-id\0'
    body = struct.pack('>IIII4s', 1, 0, 3, 4, bytes(4))[:0]
    body += struct.pack('>II', 1, 0) + struct.pack('>III4s', 3, 4, 0, b'abc\0') + struct.pack('>IIIII', 3, 8, 11, 356, rev) + struct.pack('>II', 2, 9)
    size = 40 + len(body) + len(strings) + extra
    return struct.pack('>10I', 0xd00dfeed, size, 40, 40 + len(body), 28, 17, 16, 0, len(strings), len(body)) + body + strings + bytes(extra)


def boot(trees, dtb=None):
    page = lambda data: data.ljust(-(-len(data) // 4096) * 4096, b'\0')
    head = bytearray(4096)
    head[:8] = b'ANDROID!'
    struct.pack_into('<9I', head, 8, 5000, 0, 100, 0, 0, 0, 0, 4096, 2)
    struct.pack_into('<I', head, 1648, len(trees) if dtb is None else dtb)
    return bytes(head) + page(b'k' * 5000) + page(b'r' * 100) + trees


class SelectTree(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.d = Path(folder.name)
        self.trees = [tree(0x10000), tree(0x20000, 8), tree(0x20001, 4)]
        self.boot = self.d / 'boot.img'
        self.boot.write_bytes(boot(b''.join(self.trees)))

    def run_tool(self, output='out/base.dtb'):
        return subprocess.run([sys.executable, '-B', TOOL, self.boot, self.d / output], capture_output=True, text=True)

    def refused(self, output='out/base.dtb'):
        before = {p: p.read_bytes() for p in self.d.rglob('*') if p.is_file()}
        result = self.run_tool(output)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertNotIn('Traceback', result.stderr)
        self.assertEqual({p: p.read_bytes() for p in self.d.rglob('*') if p.is_file()}, before)

    def test_normal(self):
        for _ in range(2):        # 第二次换掉已有的输出
            self.assertEqual(self.run_tool().returncode, 0)
            self.assertEqual((self.d / 'out/base.dtb').read_bytes(), self.trees[2])
        self.assertEqual(os.listdir(self.d / 'out'), ['base.dtb'])

    def test_output_is_the_backup(self):
        (self.d / 'link').symlink_to('boot.img')
        os.link(self.boot, self.d / 'hard')
        for output in ('boot.img', 'link', 'hard', '../' + self.d.name + '/boot.img'):
            with self.subTest(output):
                self.refused(output)

    def test_damaged_input_keeps_the_old_output(self):
        self.run_tool()
        whole, trees = self.boot.read_bytes(), b''.join(self.trees)
        short = tree(0x20001, 4)[:4] + struct.pack('>I', 5000) + tree(0x20001, 4)[8:]
        cases = {'末尾少 1 字节': whole[:-1], '末尾少 64 字节': whole[:-64], '只有头部': whole[:4096], '空文件': b'', '不是 boot 镜像': b'x' * 9000,
                 '这一段比设备树短': boot(trees, len(trees) - 4), '设备树之间有别的内容': boot(self.trees[0] + b'junk' + self.trees[2]),
                 '最后一份声明的长度超出这一段': boot(self.trees[0] + short), '两份都符合': boot(self.trees[2] * 2), '没有符合的': boot(self.trees[0]),
                 '声明的长度是 0': boot(self.trees[0] + b'\xd0\x0d\xfe\xed' + bytes(60)), '属性超出设备树': boot(trees[:64] + b'\x7f' + trees[65:])}
        for label, content in cases.items():
            with self.subTest(label):
                self.boot.write_bytes(content)
                self.refused()

    def test_temporary_file_of_somebody_else(self):
        (self.d / 'out').mkdir()
        (self.d / 'out/base.dtb.part77').write_bytes(b'mine')
        code = 'import os, runpy, sys; os.getpid = lambda: 77; sys.argv = sys.argv[1:]; runpy.run_path(sys.argv[0], run_name="__main__")'
        result = subprocess.run([sys.executable, '-B', '-c', code, TOOL, self.boot, self.d / 'out/base.dtb'], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual({p.name: p.read_bytes() for p in (self.d / 'out').iterdir()}, {'base.dtb.part77': b'mine'})


if __name__ == '__main__':
    unittest.main()
