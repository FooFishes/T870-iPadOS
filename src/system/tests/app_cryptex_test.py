#!/usr/bin/env python3
"""src/kernel/app-cryptex.py 的测试，由 run.sh 运行。IPSW 是现做的压缩包，镜像的内容用假的 APFS 代替。"""
import importlib.util
import io
import plistlib
import sys
import tempfile
import unittest
import zipfile
from hashlib import sha384
from contextlib import redirect_stdout
from pathlib import Path

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location('app_cryptex', Path(__file__).resolve().parents[2] / 'kernel/app-cryptex.py')
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)

IMAGE, TRUST = bytes(8 * tool.apfs.BLOCK), b'trust'
PAIR = {'Cryptex1,AppOS': 'a.dmg', 'Cryptex1,AppTrustCache': 'a.dmg.trustcache'}


class Volume:
    """只有名字、编号和几个文件。"""
    name, files = 'AppCryptex', {2: {'usr': 3}, 3: {'libexec': 4}, 4: {'webbookmarksd': 5}}
    super = bytes(240) + bytes(range(16)) + bytes(16)

    def __init__(self, path):
        self.path = path

    def children(self, inode):
        return self.files[inode].items()


class AppCryptex(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.d = Path(folder.name)
        self.addCleanup(setattr, tool.apfs, 'Volume', tool.apfs.Volume)
        tool.apfs.Volume = Volume

    def run_on(self, identities, files, volume=Volume):
        tool.apfs.Volume = volume
        with zipfile.ZipFile(self.d / 'x.ipsw', 'w') as ipsw:
            ipsw.writestr('BuildManifest.plist', plistlib.dumps({'BuildIdentities': [
                {'Manifest': {part: {'Info': {'Path': path}, 'Digest': sha384(self.FILES.get(path, b'')).digest()} for part, path in identity.items()}}
                for identity in identities]}))
            for name, data in files.items():
                ipsw.writestr(name, data)
        out = Path(tempfile.mkdtemp(dir=self.d))
        with redirect_stdout(io.StringIO()):
            tool.extract(self.d / 'x.ipsw', out)
        return {path.name: path.read_bytes() for path in out.iterdir()}

    FILES = {'a.dmg': IMAGE, 'a.dmg.trustcache': TRUST}

    def test_pair(self):
        # 有的条目没有这一组，其余的都相同
        self.assertEqual(self.run_on([PAIR, {}, PAIR], self.FILES), {'image': IMAGE, 'trust': TRUST, 'uuid': bytes(range(16))})

    def test_refused(self):
        class Other(Volume):
            name = 'OS'

        class Empty(Volume):
            files = {2: {'usr': 3}, 3: {}}
        for what, identities, files, volume in (
                ('没有这一组', [{}], self.FILES, Volume), ('两组不同', [PAIR, {**PAIR, 'Cryptex1,AppTrustCache': 'b'}], self.FILES, Volume),
                ('有的条目缺信任列表', [PAIR, {'Cryptex1,AppOS': 'a.dmg'}], self.FILES, Volume), ('只有信任列表', [{'Cryptex1,AppTrustCache': 'a.dmg.trustcache'}], self.FILES, Volume),
                ('包里没有镜像', [PAIR], {'a.dmg.trustcache': TRUST}, Volume), ('包里没有信任列表', [PAIR], {'a.dmg': IMAGE}, Volume),
                ('镜像与摘要不符', [PAIR], {**self.FILES, 'a.dmg': IMAGE[:-1] + b'x'}, Volume), ('信任列表与摘要不符', [PAIR], {**self.FILES, 'a.dmg.trustcache': b'Trust'}, Volume), ('是别的卷', [PAIR], self.FILES, Other), ('缺少需要的程序', [PAIR], self.FILES, Empty)):
            with self.subTest(what), self.assertRaises((SystemExit, KeyError)):
                self.run_on(identities, files, volume)

    def test_folder_in_use(self):
        (self.d / 'image').write_bytes(b'old')
        with self.assertRaises(SystemExit):
            tool.extract(self.d / 'x.ipsw', self.d)
        self.assertEqual((self.d / 'image').read_bytes(), b'old')


if __name__ == '__main__':
    unittest.main()
