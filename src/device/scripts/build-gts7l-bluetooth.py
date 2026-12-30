#!/usr/bin/env python3
"""编译蓝牙驱动，生成静态库。芯片固件来自平板自己的分区备份 t870/firmware/bt，不在仓库里；没有就停下。
只测试其余部分时用环境变量 WIRELESS=none，这时不放固件，驱动启动后自己停下。"""
import importlib.util
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(ROOT / 'scripts')]
from kernel_target import TRIPLE  # noqa: E402

SOURCE = ROOT / 'kits/gts7lwifi/Gts7lBluetooth'
OUT = ROOT / 'build/gts7l-bluetooth'
FIRMWARE = {'patch': 'htbtfw20.tlv', 'settings': 'htnv20.bin'}
WIRELESS = os.environ.get('WIRELESS') != 'none'


def load(name):
    """设备层的脚本在构建目录和仓库里都可能存在。"""
    path = next(p for p in (HERE / name, Path(os.environ.get('UNIXNU_DEVICE', '')) / 'scripts' / name) if p.is_file())
    spec = importlib.util.spec_from_file_location(path.stem.replace('-', '_'), path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def firmware(name):
    roots = [Path(os.environ[key]) / up for key, up in (('IPADOS', '.'), ('UNIXNU_DEVICE', '../..')) if os.environ.get(key)]
    return next((p for p in (root / 't870/firmware/bt' / name for root in roots) if p.is_file() and p.stat().st_size), None)


def embed(files, target):
    lines = ['.section __DATA,__data']
    for name, file in files.items():
        path = firmware(file) if WIRELESS else None
        print(f'{file}：{path or "WIRELESS=none，没有放进去"}')
        lines += ['.p2align 4', f'.globl _gts7l_bluetooth_{name}_start', f'_gts7l_bluetooth_{name}_start:', *([f'.incbin "{path}"'] if path else []),
                  f'.globl _gts7l_bluetooth_{name}_end', f'_gts7l_bluetooth_{name}_end:', '.quad 0']
    source = target.with_suffix('.S')
    source.write_text('\n'.join(lines) + '\n')
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot', '-c', source, '-o', target], check=True)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    archive = OUT / 'libGts7lBluetooth.a'
    archive.unlink(missing_ok=True)
    if WIRELESS and (missing := [file for file in FIRMWARE.values() if not firmware(file)]):
        raise SystemExit(f'没有蓝牙固件 t870/firmware/bt/{"、".join(missing)}。不要无线时写 WIRELESS=none')
    platform, ufs = load('build-gts7l-platform.py'), load('build-gts7l-ufs.py')
    objects = [OUT / f'{name}.o' for name in ('BluetoothProtocol', 'Gts7lBluetooth', 'SerialPort')]
    ufs.compile_core(SOURCE / 'BluetoothProtocol.c', objects[0])
    for target in objects[1:]:
        ufs.compile_object(platform, SOURCE / f'{target.stem}.cpp', target)
    objects.append(OUT / 'firmware.o')
    embed(FIRMWARE, objects[-1])
    subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)
    print(archive)


if __name__ == '__main__':
    main()
