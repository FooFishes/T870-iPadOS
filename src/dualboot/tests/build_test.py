#!/usr/bin/env python3
"""build.py 的测试，由 run.sh 运行。两个 boot 镜像和字体都是现做的，选择程序真的编译一次。用法：build_test.py [另一份 build.py]"""
import errno
import gzip
import hashlib
import importlib.util
import io
import os
import random
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

TOOL = Path(sys.argv.pop(1) if len(sys.argv) > 1 and sys.argv[1].endswith('.py') else Path(__file__).resolve().parents[1] / 'build.py')
PARTITION, VBMETA = 71303168, 60000000
page = lambda data: data.ljust(-(-len(data) // 4096) * 4096, b'\0')


def load(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def boot(kernel, ramdisk, dtb, partition):
    head = bytearray(4096)
    head[:8] = b'ANDROID!'
    struct.pack_into('<9I', head, 8, len(kernel), 0, len(ramdisk), 0, 0, 0, 0, 4096, 2)
    struct.pack_into('<II', head, 1644, 1660, len(dtb))
    out = bytes(head) + page(kernel) + page(ramdisk) + page(dtb)
    if partition:
        footer = b'AVBf' + bytes(16) + struct.pack('>QQ', VBMETA, 4096) + bytes(28)
        out = (out + b'SEANDROIDENFORCE').ljust(VBMETA, b'\0') + b'AVB0'.ljust(PARTITION - VBMETA - 64, b'\0') + footer
    return out


def arm64(size, seed, room):
    data = bytearray(random.Random(seed).randbytes(size))
    struct.pack_into('<IIQQ', data, 0, 0x91005A4D, 0x14000000, 0x80000, room)
    data[0x38:0x3C] = b'ARMd'
    return bytes(data)


class Build(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.d = Path(folder.name)
        font = self.d / 'uefi/Mu_Basecore/MdeModulePkg/Universal/Console/GraphicsConsoleDxe/LaffStd.c'
        font.parent.mkdir(parents=True)
        font.write_text(''.join(f'{{ 0x{c:04x}, 0x00, {{{", ".join(["0x00"] * 19)}}} }},\n' for c in range(0x20, 0x7F)))
        self.kernel, self.shim = arm64(70000, 1, 0x1000000), arm64(9000, 2, 0x10000)
        self.payload = b'UNXNFAT1' + random.Random(3).randbytes(50001)
        (self.d / 'android.img').write_bytes(boot(self.kernel, b'ramdisk' * 900, b'tree' * 900, True))
        (self.d / 'ipados.img').write_bytes(boot(gzip.compress(self.shim), self.payload, b'tree' * 90, False))

    def run_tool(self, output='dual.img', *options):
        return subprocess.run([sys.executable, '-B', TOOL, self.d / 'android.img', self.d / 'ipados.img', self.d / output, *options],
                              capture_output=True, text=True, env={**os.environ, 'UEFI': str(self.d / 'uefi')})

    def refused(self, *arguments):
        state = lambda: {p.name: (p.is_symlink(), p.read_bytes()) for p in self.d.iterdir() if p.is_file()}
        before = state()
        result = self.run_tool(*arguments)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertTrue(state() == before, '失败时不应当改动任何文件')

    def test_normal(self):
        (self.d / 'dual.img').write_bytes(b'old')
        result = self.run_tool('dual.img', '--elf', self.d / 'stage.elf')
        self.assertEqual(result.returncode, 0, result.stderr)
        out = (self.d / 'dual.img').read_bytes()
        self.assertEqual((len(out), out[VBMETA:VBMETA + 4], out[-64:-60]), (PARTITION, b'AVB0', b'AVBf'))
        image = zlib.decompressobj(31).decompress(out[4096:4096 + struct.unpack_from('<I', out, 8)[0]])
        stage = struct.unpack_from('<I', image)[0] % (1 << 26) * 4
        fields = struct.unpack_from('<8s12I', image, stage + 8)
        self.assertEqual((fields[0], image[4:16], image[24:70000]), (b'GTS7DUAL', self.kernel[4:16], self.kernel[24:]))
        self.assertEqual((image[fields[6]:fields[6] + fields[7]], image[fields[8]:fields[8] + fields[9]]), (self.shim, self.payload))
        self.assertEqual((self.d / 'stage.elf').read_bytes()[:4], b'\x7fELF')
        self.assertFalse(list(self.d.glob('*.part*')))

    def test_output_is_an_input(self):
        (self.d / 'link').symlink_to('android.img')
        os.link(self.d / 'ipados.img', self.d / 'hard')
        for output in ('android.img', 'ipados.img', 'link', 'hard', 'uefi/../android.img'):
            with self.subTest(output):
                self.refused(output)

    def test_elf_is_another_file(self):
        (self.d / 'dual.img').write_bytes(b'old')
        for elf in ('android.img', 'ipados.img', 'dual.img'):
            with self.subTest(elf):
                self.refused('dual.img', '--elf', self.d / elf)

    def test_failure_keeps_the_old_output(self):
        (self.d / 'dual.img').write_bytes(b'old')
        packed, whole = gzip.compress(self.shim), (self.d / 'ipados.img').read_bytes()
        damaged = bytearray(packed)
        damaged[len(damaged) // 2] ^= 0x10
        cases = {f'gzip 少 {n} 字节': boot(packed[:-n], self.payload, b'', False) for n in (1, 8, 14, 5000)}
        cases |= {'gzip 损坏': boot(bytes(damaged), self.payload, b'', False), '镜像少一半': whole[:len(whole) // 2],
                  '没有 payload': boot(packed, b'other', b'', False), '空文件': b''}
        for label, content in cases.items():
            with self.subTest(label):
                (self.d / 'ipados.img').write_bytes(content)
                self.refused()
        (self.d / 'ipados.img').write_bytes(whole)
        self.refused('dual.img', '--timeout', '0')
        for font in self.d.rglob('LaffStd.c'):       # 编译选择程序这一步失败
            font.write_text('')
        self.refused()

    def test_files_of_somebody_else(self):
        """名称正好相同的临时文件不是我们建的：不能覆盖，也不能删除。"""
        build = load(TOOL)
        self.addCleanup(setattr, os, 'getpid', os.getpid)
        os.getpid = lambda: 77
        (self.d / 'dual.img').write_bytes(b'old image')
        (self.d / 'stage.elf').write_bytes(b'old elf')
        for name in ('dual.img.part77', 'stage.elf.part77', 'dual.img.old77', 'stage.elf.old77'):
            with self.subTest(name):
                (self.d / name).write_bytes(b'mine')
                state = {p.name: p.read_bytes() for p in self.d.iterdir() if p.is_file()}
                try:
                    build.publish([(self.d / 'dual.img', b'new image'), (self.d / 'stage.elf', b'new elf')])
                except OSError:
                    self.assertEqual({p.name: p.read_bytes() for p in self.d.iterdir() if p.is_file()}, state)
                self.assertEqual((self.d / name).read_bytes(), b'mine')
                (self.d / name).unlink()

    def test_image_and_elf_belong_together(self):
        """第 n 次改名失败，或者在那里断电（kill）：镜像和 ELF 不能来自不同的构建。"""
        code = ('import importlib.util, os, sys\n'
                'from pathlib import Path\n'
                'spec = importlib.util.spec_from_file_location("build", sys.argv[1]); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)\n'
                'left, real = int(sys.argv[3]), os.replace\n'
                'def broken(*a):\n'
                '    global left\n'
                '    left -= 1\n'
                '    if not left:\n'
                '        if sys.argv[4] == "kill": os._exit(9)\n'
                '        raise OSError(5, "I/O error")\n'
                '    real(*a)\n'
                'os.replace = broken\n'
                'd = Path(sys.argv[2])\n'
                'm.publish([(d / "dual.img", b"new image"), (d / "stage.elf", b"new elf")])\n')
        for had_old in (True, False):
            for how in ('error', 'kill'):
                for n in (1, 2, 3):
                    with self.subTest(old=had_old, how=how, n=n), tempfile.TemporaryDirectory() as folder:
                        d = Path(folder)
                        old = {'dual.img': b'old image', 'stage.elf': b'old elf'} if had_old else {}
                        for name, data in old.items():
                            (d / name).write_bytes(data)
                        result = subprocess.run([sys.executable, '-B', '-c', code, TOOL, d, str(n), how], capture_output=True, text=True)
                        now = {p.name: p.read_bytes() for p in d.iterdir()}
                        if result.returncode == 0:
                            self.assertEqual(now, {'dual.img': b'new image', 'stage.elf': b'new elf'})
                        elif how == 'error':
                            self.assertEqual(now, old)
                        else:
                            self.assertIn((now.get('dual.img', b'')[:3], now.get('stage.elf', b'')[:3]),
                                          {(b'old', b'old'), (b'old', b''), (b'new', b''), (b'new', b'new'), (b'', b'')})

    def publish(self, folder, had_old=True, broken=None):
        """运行一次 publish，镜像和 ELF 在两个目录里。返回依次做了什么；第 broken 次同步出错。"""
        image, elf, steps, count = folder / 'a/dual.img', folder / 'b/stage.elf', [], 0
        for path, old in (image, b'old image'), (elf, b'old elf'):
            path.parent.mkdir()
            if had_old:
                path.write_bytes(old)
        real = os.fsync, os.replace, os.unlink
        short = lambda path: Path(path).name.replace(str(os.getpid()), '')

        def fsync(handle):
            nonlocal count
            count += 1
            path = Path(os.readlink(f'/proc/self/fd/{handle}'))
            steps.append(('sync', path.name) if path.is_dir() else ('sync', short(path), path.read_bytes()))
            if count == broken:
                raise OSError(errno.EIO, 'I/O error')
            real[0](handle)

        def replace(source, target):
            steps.append(('replace', short(target)))
            real[1](source, target)

        def unlink(path, *more, **options):
            if Path(path).name in ('dual.img', 'stage.elf'):
                steps.append(('unlink', short(path)))
            real[2](path, *more, **options)

        with mock.patch.multiple(os, fsync=fsync, replace=replace, unlink=unlink):
            load(TOOL).publish([(image, b'new image'), (elf, b'new elf')])
        return steps

    def test_every_step_reaches_the_disk_first(self):
        """文件的内容在换之前写进磁盘；每一步的目录也写进磁盘以后，才做下一步。"""
        with tempfile.TemporaryDirectory() as folder:
            steps = self.publish(Path(folder))
        self.assertCountEqual(steps[:-6], [('sync', 'dual.img.part', b'new image'), ('sync', 'stage.elf.part', b'new elf'),
                                           ('sync', 'dual.img.old', b'old image'), ('sync', 'stage.elf.old', b'old elf')])
        self.assertEqual(steps[-6:], [('unlink', 'stage.elf'), ('sync', 'b'), ('replace', 'dual.img'), ('sync', 'a'), ('replace', 'stage.elf'), ('sync', 'b')])

    def test_sync_error(self):
        """任何一次同步出错，都和原来一样，也不留下临时文件。"""
        for had_old, syncs in (True, 7), (False, 5):
            for n in range(1, syncs + 1):
                with self.subTest(old=had_old, n=n), tempfile.TemporaryDirectory() as folder:
                    d = Path(folder)
                    with self.assertRaises(OSError):
                        self.publish(d, had_old, n)
                    self.assertEqual({p.name: p.read_bytes() for p in d.rglob('*') if p.is_file()}, {'dual.img': b'old image', 'stage.elf': b'old elf'} if had_old else {})

    def test_folders_that_cannot_be_synced(self):
        real = os.fsync

        def fsync(handle):
            if Path(os.readlink(f'/proc/self/fd/{handle}')).is_dir():
                raise OSError(errno.EINVAL, 'Invalid argument')
            real(handle)

        build = load(TOOL)
        with mock.patch.object(os, 'fsync', fsync):
            build.publish([(self.d / 'dual.img', b'one')])
        flag = os.O_DIRECTORY
        del os.O_DIRECTORY           # Windows 没有它，也不能打开目录
        self.addCleanup(setattr, os, 'O_DIRECTORY', flag)
        with mock.patch.object(os, 'open', side_effect=PermissionError):
            build.publish([(self.d / 'dual.img', b'two')])
        self.assertEqual((self.d / 'dual.img').read_bytes(), b'two')

    def test_verify_knows_the_elf(self):
        """verify.py 接受这次构建的镜像；ELF 是另一次构建的，或者不完整时，都能看出来。"""
        elf, other = self.d / 'stage.elf', self.d / 'other.elf'
        self.assertEqual(self.run_tool('other.img', '--elf', other, '--qemu').returncode, 0)
        self.assertEqual(self.run_tool('dual.img', '--elf', elf, '--remember', '2').returncode, 0)
        verify = load(TOOL.with_name('verify.py'))
        verify.ANDROID_SHA256 = hashlib.sha256((self.d / 'android.img').read_bytes()).hexdigest()

        def result(*options):
            verify.FAILED.clear()
            with mock.patch.object(sys, 'argv', ['verify.py', *map(str, [self.d / 'dual.img', self.d / 'android.img', self.d / 'ipados.img', *options])]):
                with redirect_stdout(io.StringIO()), self.assertRaises(SystemExit) as end:
                    verify.main()
            return end.exception.code, list(verify.FAILED)

        self.assertEqual(result(), (0, []))
        self.assertEqual(result('--elf', elf), (0, []))
        wrong = ('不要刷写', ['ELF 与镜像里的选择程序是同一次构建的'])
        self.assertEqual(result('--elf', other), wrong)
        whole = elf.read_bytes()
        at = whole.index(b'GTS7DUAL') - 8                    # .stage 的开头

        def changed(*edits):
            out = bytearray(whole)
            for place, layout, value in edits:
                struct.pack_into(layout, out, place, value)
            return bytes(out)

        # 每个段的说明是 64 字节：名称、类型各 4 字节，标志、地址、偏移、长度各 8 字节
        table, = struct.unpack_from('<Q', whole, 40)
        count, names = struct.unpack_from('<2H', whole, 60)
        entry = next(table + i * 64 for i in range(count) if struct.unpack_from('<Q', whole, table + i * 64 + 24)[0] == at)
        length, = struct.unpack_from('<Q', whole, entry + 32)
        huge, differs = 2 ** 64 - 1, (at + 200, 'B', whole[at + 200] ^ 1)
        spare = next(table + i * 64 for i in range(count) if i not in (0, names, (entry - table) // 64))
        cases = {'代码差一个字节': changed(differs), '最后一个字节不同': changed((at + length - 1, 'B', whole[at + length - 1] ^ 1)),
                 '不是 ELF': b'text', '空文件': b'', '只有开头': whole[:63], '少最后一个字节': whole[:-1], '少一半': whole[:len(whole) // 2],
                 '标记不同': changed((at + 64, 'B', 1)), '偏移超出文件': changed((entry + 24, '<Q', huge)), '长度超出文件': changed((entry + 32, '<Q', huge)),
                 '段表超出文件': changed((40, '<Q', huge)), '段数太多': changed((60, '<H', 65535)), '没有段': changed((60, '<H', 0)),
                 '每项长度不对': changed((58, '<H', 0)), '名称表的编号不对': changed((62, '<H', count)), '名称不对': changed((entry, '<I', 0xffffffff)),
                 '没有内容的段': changed((entry + 4, '<I', 8)), '有两个 .stage': changed((spare, '<8s', whole[entry:entry + 8]))}
        # 段的长度变短，只剩前面相同的部分；后面有没有不同都不能算通过
        for short in (0, 72, 73, 200, length - 4096, length - 1, length + 1):
            cases[f'段长 {short}'] = changed((entry + 32, '<Q', short))
            cases[f'段长 {short}，第 200 字节不同'] = changed((entry + 32, '<Q', short), differs)
        for label, content in cases.items():
            with self.subTest(label):
                other.write_bytes(content)
                self.assertEqual(result('--elf', other), wrong)


if __name__ == '__main__':
    unittest.main()
