#!/usr/bin/env python3
"""kernel-args.py 的测试，由 run.sh 运行。最后一组用真正的 board.toml 和 build.sh 里的日用参数。"""
import json
import re
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

SRC = Path(__file__).resolve().parents[2]
TOOL = SRC / 'uefi/kernel-args.py'
TEST = '"ps-hold=0xc264000", "autoreset=60", "gts7l-pmgr=1", "gts7l-ufs=1"'


class KernelArguments(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.board = Path(folder.name) / 'board.toml'
        self.write(f'"serial=3", "level=3", "-x", "aks=1", {TEST}')

    def write(self, arguments):
        self.board.write_text(f'[payload]\n# 说明\nkernel_args = [{arguments}]\ntext = "kernel_args"\n', encoding='utf-8')

    def tool(self, *arguments):
        return subprocess.run([sys.executable, '-B', TOOL, *arguments], capture_output=True, text=True)

    def merge(self, given):
        result = self.tool('merge', self.board, given)
        self.assertEqual(result.returncode, 0, result.stderr)
        text = self.board.read_text(encoding='utf-8')
        self.assertEqual(re.sub(r'(?m)^kernel_args = .*$', '', text), '[payload]\n# 说明\n\ntext = "kernel_args"\n')
        return tomllib.loads(text)['payload']['kernel_args']

    def refused(self, *arguments):
        before = self.board.read_bytes()
        self.assertNotEqual(self.tool(*arguments).returncode, 0, arguments)
        self.assertEqual(self.board.read_bytes(), before)

    def test_replaces_the_test_arguments(self):
        self.assertEqual(self.merge('"a=1", "b=/p/q.r:s,t&u"'), ['serial=3', 'level=3', '-x', 'aks=1', 'a=1', 'b=/p/q.r:s,t&u'])

    def test_later_wins(self):
        self.assertEqual(self.merge('"a=1", "level=4", "a=2"'), ['serial=3', '-x', 'aks=1', 'level=4', 'a=2'])

    def test_without_equals_sign(self):
        self.assertEqual(self.merge('"-v", "-x", "-v", "aks"'), ['serial=3', 'level=3', '-x', '-v', 'aks'])
        self.assertEqual(self.tool('check', self.board).returncode, 0)

    def test_similar_names_are_different(self):
        self.assertEqual(self.merge('"level-two=1", "leve=2", "x=1", "a=b=c", "a-b=1"'),
                         ['serial=3', 'level=3', '-x', 'aks=1', 'level-two=1', 'leve=2', 'x=1', 'a=b=c', 'a-b=1'])

    def test_unusable_arguments(self):
        for given in ('"a=*"', '"a b"', '"=1"', '""', '"a=\\"1"', 'a=1', '"a=1" "b=1"', '1', '"a=字"', '"' + 'x' * 1000 + '"'):
            with self.subTest(given[:20]):
                self.refused('merge', self.board, given)

    def test_length(self):
        rest = len('serial=3 level=3 -x aks=1 ')
        self.assertEqual(len(' '.join(self.merge(f'"{"y" * (1023 - rest)}"'))), 1023)
        self.setUp()
        self.refused('merge', self.board, f'"{"y" * (1024 - rest)}"')

    def test_check_refuses_repeats(self):
        for arguments in ('"a=1", "a=2"', '"a=1", "a=1"', '"-v", "b=1", "-v"', '"a", "a=1"'):
            with self.subTest(arguments):
                self.write(arguments)
                self.refused('check', self.board)
        report = self.board.with_suffix('.json')
        report.write_text(json.dumps({'kernel_args': 'a=1 -v b=2'}))
        self.assertEqual(self.tool('check', report).stdout, 'a=1 -v b=2\n')
        report.write_text(json.dumps({'kernel_args': 'a=1 -v a=2'}))
        self.assertNotEqual(self.tool('check', report).returncode, 0)

    def test_daily_arguments(self):
        """日用参数：每个只出现一次，除了被代替的，内容和顺序与两份来源相同。"""
        source = (SRC / 'device/board.toml').read_text(encoding='utf-8')
        daily = re.search(r"(?m)^DAILY_ARGS='(.*)'$", (SRC / 'uefi/build.sh').read_text(encoding='utf-8'))[1]
        base = tomllib.loads(source)['payload']['kernel_args']
        given = tomllib.loads(f'a = [{daily}]')['a']
        self.board.write_text(source, encoding='utf-8')
        result = self.tool('merge', self.board, daily)
        self.assertEqual(result.returncode, 0, result.stderr)
        merged = tomllib.loads(self.board.read_text(encoding='utf-8'))['payload']['kernel_args']
        names = [a.split('=', 1)[0] for a in merged]
        self.assertEqual(len(names), len(set(names)))
        old = [a for a in base if a not in tomllib.loads(f'a = [{TEST}]')['a']] + given
        self.assertEqual(merged, [a for i, a in enumerate(old) if a.split('=', 1)[0] not in {b.split('=', 1)[0] for b in old[i + 1:]}])
        self.assertEqual(self.tool('check', self.board).stdout.strip(), ' '.join(merged))


if __name__ == '__main__':
    unittest.main()
