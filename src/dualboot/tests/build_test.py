#!/usr/bin/env python3
"""build.py 的测试，由 run.sh 运行。两个 boot 镜像和字体都是现做的，选择程序真的编译一次。用法：build_test.py [另一份 build.py]"""
import gzip
import os
import random
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

TOOL = Path(sys.argv.pop(1) if len(sys.argv) > 1 and sys.argv[1].endswith('.py') else Path(__file__).resolve().parents[1] / 'build.py')
PARTITION, VBMETA = 71303168, 60000000
page = lambda data: data.ljust(-(-len(data) // 4096) * 4096, b'\0')


def boot(kernel, ramdisk, dtb, partition):
    head = bytearray(4096)
    head[:8] = b'ANDROID!'
    struct.pack_into('<9I', head, 8, len(kernel), 0, len(ramdisk), 0, 0, 0, 0, 4096, 2)
    struct.pack_into('<I', head, 1648, len(dtb))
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


if __name__ == '__main__':
    unittest.main()
