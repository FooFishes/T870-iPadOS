#!/usr/bin/env python3
"""make-data.py 的测试：python3 make_data_test.py。只看插件的取舍，不需要系统盘。"""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOL = Path(__file__).resolve().parents[1] / 'make-data.py'
# 换掉读取系统卷的一步，给一个只有根目录的包
RUN = '''import importlib.util, sys, tarfile
spec = importlib.util.spec_from_file_location('make_data', sys.argv[1]); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
class Fake:
    DEVNULL = None
    @staticmethod
    def run(command, **_):
        with tarfile.open(command[-1], 'w') as tar:
            for name in ['.'] + [f'./{"/".join(p.split("/")[:n])}' for p in list(m.SETTINGS) + list(m.OVERRIDES) for n in range(1, p.count('/') + 1)]:
                item = tarfile.TarInfo(name); item.type = tarfile.DIRTYPE; tar.addfile(item)
m.subprocess = Fake
m.pack('disk.img', sys.argv[2], *sys.argv[3:])
'''


class Plugin(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.d = Path(folder.name)
        self.plugin = self.d / 'NativeAdrenoMetal.bundle'
        self.plugin.mkdir()
        (self.plugin / 'Info.plist').write_text('x')

    def pack(self, *plugin):
        return subprocess.run([sys.executable, '-B', '-c', RUN, TOOL, self.d / 'out.tar', *plugin], capture_output=True, text=True)

    def test_included(self):
        result = self.pack(self.plugin)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b'NativeAdrenoMetal.bundle/Info.plist', (self.d / 'out.tar').read_bytes())

    def test_missing_is_an_error(self):
        result = self.pack(self.d / 'other.bundle')
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.d / 'out.tar').exists())

    def test_none(self):
        for arguments in ((), ('none',)):
            result = self.pack(*arguments)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('没有 Metal 插件', result.stdout)
            self.assertNotIn(b'NativeAdrenoMetal', (self.d / 'out.tar').read_bytes())


if __name__ == '__main__':
    unittest.main()
