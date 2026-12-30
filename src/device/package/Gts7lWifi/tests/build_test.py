#!/usr/bin/env python3
"""build-gts7l-wifi.py 的增量编译：改动任何一个用到的文件，都要重新编译受影响的目标，而且只重新编译这些。
缺少组件或固件时要停下，除非写明 WIRELESS=none；蓝牙的 build-gts7l-bluetooth.py 同样。
上游组件是现做的，每个源文件只有几行。由 run.sh 运行；也可以给出另一份脚本：build_test.py <脚本>"""
import contextlib
import importlib.util
import io
import os
import shutil
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path

SCRIPT = Path(sys.argv.pop(1) if len(sys.argv) > 1 and sys.argv[1].endswith('.py') else Path(__file__).resolve().parents[3] / 'scripts/build-gts7l-wifi.py')
XCRUN = '#!/bin/bash\n[ "$1" != ar ] || exec "$@"\nshift\nif [ "$1" = --version ]; then echo "$FAKE_VERSION"; exit; fi\nexec clang "$@"\n'


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


class Incremental(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.d = Path(folder.name)
        write(self.d / 'bin/xcrun', XCRUN)
        (self.d / 'bin/xcrun').chmod(0o755)
        sys.modules['kernel_target'] = types.SimpleNamespace(TRIPLE='arm64-apple-ios17.0', check_object=lambda data, name: None)
        environment = {'PATH': f'{self.d / "bin"}:{os.environ["PATH"]}', 'FAKE_VERSION': 'clang 1'}
        for name, value in environment.items():
            self.addCleanup(os.environ.__setitem__ if name in os.environ else lambda name, _: os.environ.pop(name, None), name, os.environ.get(name))
            os.environ[name] = value
        spec = importlib.util.spec_from_file_location('build_wifi', SCRIPT)
        self.m = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.m)
        self.m.OUT, self.m.SOURCE = self.d / 'build', self.d / 'own'
        self.m.OUT.mkdir()
        write(self.d / 'own/include/ath11k_extra.h', '#define EXTRA 1\n')
        for name in ('WifiModule', 'WifiStation', 'WifiKeys', 'WifiSystem'):
            write(self.d / f'own/{name}.c', f'int own_{name};\n')
        self.component(self.d / 'one')

    def component(self, root):
        self.m.COMPONENT = self.c = root
        ath, host = root / 'deps/linux/drivers/net/wireless/ath', root / 'deps/linux/drivers/bus/mhi/host'
        self.ath, self.host = ath / 'ath11k', host
        write(root / 'shim/include/lx_pci.h', '#define PCI 1\n')
        write(root / 'src/common.h', '#define COMMON 1\n')
        write(root / 'src/lx_a.c', '#include "common.h"\nint lx_a = COMMON;\n')
        write(root / 'src/lx_b.c', 'int lx_b = 1;\n')
        write(host / 'internal.h', '#define INTERNAL 1\n')
        write(host / 'boot.c', '#include "internal.h"\nint mhi_boot = INTERNAL;\n')
        (root / 'out/mhi-src').mkdir(parents=True)
        write(root / 'tools/sources.txt', '# 清单\nsrc/lx_a.c\nsrc/lx_b.c\nmhi:boot.c\nath12k:core.c\n')
        write(ath / 'spectral_common.h', '#define SPECTRAL 1\n')
        write(self.ath / 'core.h', '#define CORE 1\n')
        for name in self.m.ATH11K:
            write(self.ath / f'{name}.c', f'int ath11k_{name} = 1;\n')
        write(self.ath / 'core.c', '#include "core.h"\nint ath11k_core = CORE;\n')
        write(self.ath / 'dp.c', '#include "../spectral_common.h"\nint ath11k_dp = SPECTRAL;\n')
        write(self.ath / 'mac.c', self.m.CHANGES['mac.c'][0].join(['int ath11k_mac(int drop) {\n', '\n}\n']).replace('return;', 'return 0;').replace(
            'ath11k_mac_flush_tx_complete(ar);', 'return 1;'))
        self.m.CHANGES = {'mac.c': ('\treturn 1;', '\treturn 2;')}

    def build(self):
        """重新编译了哪些目标。"""
        self.m.linux_objects()
        now = {p.stem: (p.stat().st_mtime_ns, p.stat().st_ino) for p in (self.m.OUT / 'linux').glob('*.o')}
        before, self.state = getattr(self, 'state', {}), now
        return {name for name in now if now[name] != before.get(name)}

    def test_only_what_changed(self):
        everything = {'src-lx_a', 'src-lx_b', 'host-boot', *(f'ath11k-{name}' for name in self.m.ATH11K)}
        self.assertEqual(self.build(), everything)
        self.assertEqual(self.build(), set())
        for path, text, expected in (
                (self.ath / 'fw.c', 'int ath11k_fw = 2;\n', {'ath11k-fw'}),
                (self.ath / 'mac.c', None, {'ath11k-mac'}),
                (self.ath / 'core.h', '#define CORE 2\n', {'ath11k-core'}),
                (self.ath.parent / 'spectral_common.h', '#define SPECTRAL 2\n', {'ath11k-dp'}),
                (self.host / 'boot.c', '#include "internal.h"\nint mhi_boot = INTERNAL + 1;\n', {'host-boot'}),
                (self.host / 'internal.h', '#define INTERNAL 5\n', {'host-boot'}),
                (self.c / 'src/lx_b.c', 'int lx_b = 7;\n', {'src-lx_b'}),
                (self.c / 'src/common.h', '#define COMMON 9\n', {'src-lx_a'}),
                (self.c / 'shim/include/lx_pci.h', '#define PCI 2\n', everything)):
            with self.subTest(path.name):
                write(path, path.read_text() + 'int more;\n' if text is None else text)
                self.assertTrue(expected <= (rebuilt := self.build()), f'没有重新编译 {expected - rebuilt}')
                if SCRIPT.parent == Path(__file__).resolve().parents[3] / 'scripts':
                    self.assertEqual(rebuilt, expected)
                self.assertEqual(self.build(), set())

    def test_compiler_and_lost_objects(self):
        everything = self.build()
        os.environ['FAKE_VERSION'] = 'clang 2'
        self.assertEqual(self.build(), everything)
        (self.m.OUT / 'linux/src-lx_b.o').unlink()
        self.assertEqual(self.build(), {'src-lx_b'})
        target = self.m.OUT / 'linux/src-lx_a.o'
        whole = target.read_bytes()
        for damage in (lambda: target.write_bytes(b''), lambda: target.write_bytes(whole[:-8]), lambda: target.with_suffix('.d').write_bytes(b'')):
            damage()
            self.build()
            self.assertEqual(target.read_bytes(), whole)
            self.assertEqual(self.build(), set())

    def test_component_moved(self):
        self.build()
        old = self.c
        self.component(self.d / 'two')
        write(self.ath / 'fw.c', 'int ath11k_fw = 3;\n')
        write(old / 'deps/linux/drivers/net/wireless/ath/ath11k/gone.h', '')
        self.build()
        self.assertEqual((self.m.OUT / 'driver/ath11k/fw.c').read_text(), 'int ath11k_fw = 3;\n')
        for path in (self.m.OUT / 'driver').rglob('*'):
            self.assertFalse(path.is_symlink() and old in path.readlink().parents, path)

    def test_removed_source(self):
        self.build()
        write(self.c / 'tools/sources.txt', 'src/lx_a.c\n')
        self.build()
        self.assertFalse((self.m.OUT / 'linux/src-lx_b.o').exists())


class Complete(Incremental):
    """完整运行一次脚本。Mach-O 的检查和本机的 C++ 换成假的，只看缺少东西时的做法。"""
    test_only_what_changed = test_compiler_and_lost_objects = test_component_moved = test_removed_source = None

    def setUp(self):
        super().setUp()
        self.addCleanup(os.environ.update, {k: v for k, v in os.environ.items() if k in ('IPADOS', 'UNIXNU_DEVICE', 'WIRELESS')})
        os.environ.update(IPADOS=str(self.d / 'repo'))
        for name in ('UNIXNU_DEVICE', 'WIRELESS'):
            os.environ.pop(name, None)
        (self.c / 'out/mac80211').mkdir()
        write(self.d / 'own/WifiMemory.c', 'int own_memory;\n')
        self.firmware = self.d / 'repo/t870/firmware'
        for name in ('wifi/qca6390/amss20.bin', 'wifi/qca6390/m3.bin', 'wifi/qca6390/bdwlan.elf', 'wifi/qca6390/regdb.bin', 'bt/htbtfw20.tlv', 'bt/htnv20.bin'):
            write(self.firmware / name, name)

    def run_script(self, module, archive):
        """返回 (错误, 静态库里的文件)。"""
        fake = types.SimpleNamespace(compile_object=lambda _, source, target, *flags: write(target, 'x'), compile_core=lambda source, target: write(target, 'x'),
                                     object_symbols=lambda data: (None, []))
        module.load = lambda name: fake
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                module.main()
        except SystemExit as error:
            return str(error), None if not archive.exists() else 'stale'
        return None, subprocess.run(['ar', 't', archive], capture_output=True, text=True, check=True).stdout.split()

    def wifi(self):
        return self.run_script(self.m, self.m.OUT / 'libGts7lWifi.a')

    def test_wifi_parts(self):
        error, files = self.wifi()
        self.assertIsNone(error)
        self.assertIn('ath11k-core.o', files)
        for name in ('amss20.bin', 'regdb.bin'):
            for damage in (lambda p: p.write_bytes(b''), Path.unlink):
                with self.subTest(name):
                    damage(self.firmware / 'wifi/qca6390' / name)
                    error, files = self.wifi()
                    self.assertIn(name, error or '')
                    self.assertIsNone(files)
            write(self.firmware / 'wifi/qca6390' / name, name)
        shutil.rmtree(self.c / 'out/mac80211')
        error, files = self.wifi()
        self.assertIn('WIRELESS=none', error or '')
        self.assertIsNone(files)

    def test_without_wireless(self):
        os.environ['WIRELESS'] = 'none'                      # 有组件也不用
        error, files = self.wifi()
        self.assertEqual((error, sorted(files)), (None, ['NetworkStack.o', 'none.o']))

    def test_bluetooth_firmware(self):
        def bluetooth():
            spec = importlib.util.spec_from_file_location('build_bluetooth', SCRIPT.with_name('build-gts7l-bluetooth.py'))
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
            module.OUT = self.d / 'bluetooth'
            return self.run_script(module, module.OUT / 'libGts7lBluetooth.a')
        self.assertEqual(bluetooth()[0], None)
        (self.firmware / 'bt/htnv20.bin').unlink()
        error, files = bluetooth()
        self.assertIn('htnv20.bin', error or '')
        self.assertIsNone(files)
        os.environ['WIRELESS'] = 'none'
        self.assertIn('firmware.o', bluetooth()[1])


if __name__ == '__main__':
    unittest.main()
