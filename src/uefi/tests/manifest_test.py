#!/usr/bin/env python3
"""manifest.py 的测试，由 run.sh 运行。内核是 fake_kernel.py 现做的。"""
import re
import subprocess
import sys
import tempfile
import unittest
from hashlib import sha256
from pathlib import Path

import fake_kernel

SRC = Path(__file__).resolve().parents[2]
TOOL = SRC / 'uefi/manifest.py'
DAILY = ' '.join(re.findall(r'"([^"]*)"', re.search(r"(?m)^DAILY_ARGS='(.*)'$", (SRC / 'uefi/build.sh').read_text(encoding='utf-8'))[1]))


class Manifest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.d = Path(folder.name)
        for name in ('package/Gts7lWifi/tests/a.c', 'package/Gts7lWifi/a.c', 'package/README.md', 'patches/xnu/series', 'scripts/a.py', 'configs/a'):
            self.write('device/' + name, name)
        self.board('a.py', 'x=1')
        self.kernel = self.d / 'kernel.macho'
        self.make()

    def write(self, name, text):
        (self.d / name).parent.mkdir(parents=True, exist_ok=True)
        (self.d / name).write_text(text, encoding='utf-8')

    def board(self, archive, argument):
        self.write('device/board.toml', f'[kernel]\narchives = ["{archive}"]\n[payload]\nkernel_args = ["{argument}"]\n')

    def tool(self, *arguments, text=None):
        return subprocess.run([sys.executable, '-B', TOOL, *arguments], input=text, capture_output=True, text=True, encoding='utf-8')

    def make(self, sensors=3, **changed):
        parts = {**fake_kernel.PARTS, **{name.replace('__', '.'): data for name, data in changed.items()}}
        self.kernel.write_bytes(fake_kernel.build({name: data for name, data in parts.items() if data is not None}, sensors))
        source = self.tool('sources', self.d / 'device').stdout.strip()
        self.assertEqual(self.tool('record', self.kernel, source).returncode, 0)

    def problems(self, line):
        result = self.tool('check', self.kernel, self.d / 'device', line)
        self.assertEqual(result.returncode != 0, bool(result.stdout), result.stderr)
        return result.stdout

    def test_contents(self):
        self.make(dsp__slpi=b'')
        lines = dict(line.split(' ', 1) for line in self.tool('contents', self.kernel).stdout.splitlines())
        self.assertEqual(lines.keys(), {*fake_kernel.PARTS, 'camera.sensors'})
        self.assertEqual(lines['wifi.amss'], f'81 {sha256(b"wifi.amss" * 9).hexdigest()}')
        self.assertEqual(lines['dsp.slpi'], '0 没有')

    def test_extract(self):
        for name, data in (('gpu.sqe', b'gpu.sqe' * 9), ('dsp.slpi', b''), ('app.trust', b'')):
            self.make(dsp__slpi=b'')
            self.assertEqual(self.tool('extract', self.kernel, name, self.d / 'part').returncode, 0)
            self.assertEqual((self.d / 'part').read_bytes(), data, name)

    def test_daily_needs_everything(self):
        self.assertEqual(self.problems(DAILY), '')
        for name in fake_kernel.PARTS:
            if name.startswith('camera.'):
                continue
            for data in (b'', None):       # 有入口没有内容，和整个驱动都没有
                with self.subTest(name, data=data):
                    self.make(**{name.replace('.', '__'): data})
                    self.assertIn(name, self.problems(DAILY))

    def test_only_what_is_enabled(self):
        self.make(**{name.replace('.', '__'): b'' for name in fake_kernel.PARTS}, sensors=0)
        for line in ('', 'gts7l-wifi=0 gts7l-gpu=4 gts7l-dsp=2 gts7l-mic=1 gts7l-camera=0', 'gts7l-dsp=8 gts7l-dsp-use=0', 'gts7l-wifi-log=1'):
            self.assertEqual(self.problems(line), '', line)
        for line, wanted in (('gts7l-gpu=5', 'gpu.gmu'), ('gts7l-dsp=3', 'dsp.slpi'), ('gts7l-dsp=0x8 gts7l-dsp-use=2', 'dsp.adsp'), ('gts7l-mic=8', 'dsp.adsp'),
                             ('gts7l-camera=1', 'camera.plugin'), ('gts7l-bluetooth=1', 'bluetooth.patch')):
            self.assertIn(wanted, self.problems(line), line)
        self.assertNotIn('dsp.files', self.problems('gts7l-dsp=8 gts7l-dsp-use=2'))

    def test_camera_sensors(self):
        self.make(sensors=0)
        self.assertEqual(self.problems('gts7l-camera=5'), '')
        self.assertIn('camera.sensors', self.problems('gts7l-camera=6'))

    def test_kernel_of_other_sources(self):
        for name in ('package/Gts7lWifi/tests/a.c', 'package/README.md'):       # 编译内核时用不到
            self.write('device/' + name, 'changed')
        self.board('a.py', 'x=2')
        self.assertEqual(self.problems(DAILY), '')
        self.write('device/package/Gts7lWifi/a.c', 'changed')
        self.assertIn('不是用现在的源码', self.problems(DAILY))
        self.make()
        self.board('b.py', 'x=2')
        self.assertIn('不是用现在的源码', self.problems(DAILY))
        self.make()
        self.write('device/patches/xnu/new.patch', '')
        self.assertIn('不是用现在的源码', self.problems(DAILY))
        self.make()
        self.kernel.write_bytes(self.kernel.read_bytes() + b'\0')
        self.assertIn('没有这个内核的编译记录', self.problems(DAILY))
        (self.d / 'build.txt').unlink()
        self.assertIn('没有这个内核的编译记录', self.problems(DAILY))

    def test_not_a_kernel(self):
        self.kernel.write_bytes(b'kernel')
        self.assertNotEqual(self.tool('check', self.kernel, self.d / 'device', DAILY).returncode, 0)

    def test_payload_of_other_kernel(self):
        self.write('payload.json', '{"kernel_sha256": "%s"}' % sha256(self.kernel.read_bytes()).hexdigest())
        self.assertEqual(self.tool('packed', self.d / 'payload.json', self.kernel).returncode, 0)
        self.make(gpu__sqe=b'other')
        self.assertNotEqual(self.tool('packed', self.d / 'payload.json', self.kernel).returncode, 0)

    @staticmethod
    def real(line):       # 清单里写的是摘要，测试里用一个数代替
        *name, value = line.split(' ')
        return ' '.join([*name, sha256(value.encode()).hexdigest()[:40 if name[0] in ('UniXNU', 'Mu-Silicium') else 64] if value.isdigit() else value])

    REST = ('UniXNU 5', 'Mu-Silicium 6', '源码 设备树和设置 7', '源码 src/uefi/Platforms 8', '文件 xnu-inputs.json 9', '文件 xnu-patches.list 10')

    def image(self, name, arguments, *lines, rest=REST):
        self.write(f'{name}.img', name + arguments)
        given = [self.real(line) for line in (*lines, *rest, *(['UEFI 1'] if not any(line.startswith('UEFI') for line in lines) else []))]
        text = '\n'.join((f'镜像 {name}.img {sha256((name + arguments).encode()).hexdigest()}', f'内核参数 {arguments}', *given,
                          self.real(f'文件 payload.img {len(arguments)}'))) + '\n'
        self.write(f'{name}.manifest', self.tool('seal', text=text).stdout)
        return self.d / f'{name}.img'

    def test_same_build(self):
        rest = '源码 内核 1', '内含 wifi.amss 81 2', '文件 kernel.macho 3', '插件 NativeAdrenoMetal.bundle 4'
        daily, test = self.image('daily', 'a=1 b=2', *rest), self.image('test', 'a=1 autoreset=300', *rest)
        result = self.tool('same', daily, test)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('- 启动参数 b=2\n+ 启动参数 autoreset=300\n内核相同，固件的源码相同\n同一次构建 ', result.stdout)
        self.assertNotIn('UEFI', result.stdout)
        result = self.tool('same', self.image('daily', 'a=1', *rest, 'UEFI 1'), self.image('test', 'a=1', *rest, 'UEFI 2'))     # 每次编译都不同
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('UEFI 分别编译', result.stdout)
        daily = self.image('daily', 'a=1 b=2', *rest)
        for i, line in enumerate(rest):       # 内核、驱动、插件或源码有一个不同
            other = self.image('other', 'a=1 b=2', *rest[:i], line + '9', *rest[i + 1:])
            result = self.tool('same', daily, other)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(result.stdout, f'- {self.real(line)}\n+ {self.real(line + "9")}\n')
        self.assertNotEqual(self.tool('same', daily, self.image('fewer', 'a=1', *rest[1:])).returncode, 0)

    def test_repeated_arguments(self):
        rest = '源码 内核 1', '文件 kernel.macho 3'
        old, turned = self.image('old', 'a=1 b=2 a=3', *rest), self.image('turned', 'a=3 b=2 a=1', *rest)     # 同样的几项，起作用的不同
        result = self.tool('same', old, turned)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('old.img 里有重复的启动参数，按最后一个比较：a\n', result.stdout)
        self.assertIn('turned.img 里有重复的启动参数，按最后一个比较：a\n', result.stdout)
        self.assertIn('- 启动参数 a=3\n+ 启动参数 a=1\n', result.stdout)
        result = self.tool('same', old, self.image('new', 'b=2 a=3', *rest))
        self.assertNotIn('+ 启动参数', result.stdout)
        self.assertNotIn('- 启动参数', result.stdout)

    def test_first_line(self):
        good = self.image('good', 'a=1', '源码 内核 1', '文件 kernel.macho 3')
        lines = (self.d / 'good.manifest').read_text(encoding='utf-8').splitlines()
        for first in ('', '   ', '镜像', lines[0].split()[-1], '别的 ' + lines[0][3:], lines[0] + ' '):
            self.write('good.manifest', '\n'.join([first, *lines[1:]]) + '\n')
            result = self.tool('same', good, good)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('不是这份镜像的清单', result.stderr, repr(first))

    def test_incomplete_manifest(self):
        full = ('源码 内核 1', '文件 kernel.macho 3', *self.REST)
        whole = self.image('whole', 'a=1', rest=full)
        self.assertIn('两份镜像完全相同', self.tool('same', whole, whole).stdout)
        cases = [('极简', ())] + [(f'少了 {line}', full[:i] + full[i + 1:]) for i, line in enumerate(full)] + \
                [('重复', full + full[:1]), ('没有记录', ('源码 内核 没有记录', *full[1:])), ('没有文件', (full[0], '文件 kernel.macho 没有', *full[2:])),
                 ('只有空格', ('源码 内核  ', *full[1:])), ('取不到版本', (*full[:2], 'UniXNU HEAD', *full[3:])), ('不是摘要', ('源码 内核 abc', *full[1:])),
                 ('摘要后面还有东西', (self.real(full[0]) + ' 没有打上', *full[1:]))]
        for what, lines in cases:         # 两份同样不完整的清单看起来相同，但什么也没有证明
            with self.subTest(what):
                result = self.tool('same', self.image('one', 'a=1', rest=lines), self.image('two', 'a=1', rest=lines))
                self.assertNotEqual(result.returncode, 0)
                self.assertNotIn('同一次构建', result.stdout)

    def test_manifest_of_another_image(self):
        first, second = (self.image(name, 'a=1', '源码 内核 1', f'文件 kernel.macho {i}') for name, i in (('first', 3), ('second', 4)))
        text = (self.d / 'second.manifest').read_text(encoding='utf-8')
        for what, change in (('换了镜像', lambda: second.write_bytes(b'x')), ('没有清单', (self.d / 'second.manifest').unlink),
                             ('改了一行', lambda: self.write('second.manifest', text.replace(self.real('macho 4'), self.real('macho 3')))), ('空的', lambda: self.write('second.manifest', ''))):
            with self.subTest(what):
                second = self.image('second', 'a=1', '源码 内核 1', '文件 kernel.macho 4')
                change()
                self.assertNotEqual(self.tool('same', first, second).returncode, 0)


if __name__ == '__main__':
    unittest.main()
