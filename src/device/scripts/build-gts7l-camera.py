#!/usr/bin/env python3
"""编译相机驱动和相机插件，生成静态库。插件（package/Gts7lCamera/plugin）是 iPadOS 的动态库，编译好后嵌进内核，开机时放到数据分区。
它的信任列表留在输出目录，由 src/uefi/build.sh 加进系统的名单。"""
import importlib.util
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(ROOT / 'scripts')]
from kernel_target import TRIPLE  # noqa: E402

SOURCE = ROOT / 'kits/gts7lwifi/Gts7lCamera'
UNIXNU = ROOT.parents[4]
OUT = ROOT / 'build/gts7l-camera'
CORE = ('Pattern', 'CameraLogic', 'Settings', 'Turns', 'Replace')
DRIVER = ('Gts7lCamera', 'CameraService', 'SyntheticCamera', 'PluginFiles', 'CameraPower', 'Cci', 'Receiver', 'SensorCamera')


def load(path):
    spec = importlib.util.spec_from_file_location(path.stem.replace('-', '_'), path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def device(name):
    """设备层的脚本在构建目录和仓库里都可能存在。"""
    return load(next(p for p in (HERE / name, Path(os.environ.get('UNIXNU_DEVICE', '')) / 'scripts' / name) if p.is_file()))


def sensor_tables():
    """传感器的资料来自平板自己的厂商文件 t870/firmware/camera，不在仓库里。没有时生成空表，相机仍可用合成画面。"""
    roots = [Path(os.environ[key]) / up for key, up in (('IPADOS', '.'), ('UNIXNU_DEVICE', '../..')) if os.environ.get(key)]
    folder = next((p for p in (root / 't870/firmware/camera' for root in roots) if p.is_dir()), Path('t870/firmware/camera'))
    source, notes = load(SOURCE / 'sensors.py').generate(folder)
    print('\n'.join(notes))
    path = OUT / 'SensorTables.c'
    path.write_text(source.replace('"Sensor.h"', f'"{SOURCE / "Sensor.h"}"'))
    return path


def embed(files, target):
    lines = ['.section __DATA,__const']
    for name, path in files.items():
        lines += ['.p2align 4', f'.globl _gts7l_camera_{name}_start', f'_gts7l_camera_{name}_start:', f'.incbin "{path}"',
                  f'.globl _gts7l_camera_{name}_end', f'_gts7l_camera_{name}_end:', '.quad 0']
    source = target.with_suffix('.S')
    source.write_text('\n'.join(lines) + '\n')
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot', '-c', source, '-o', target], check=True)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    platform, ufs = device('build-gts7l-platform.py'), device('build-gts7l-ufs.py')
    files = load(SOURCE / 'plugin/build.py').build(OUT / 'plugin')
    objects = [OUT / f'{name}.o' for name in (*CORE, *DRIVER)]
    for target in objects:
        if target.stem in CORE:
            ufs.compile_core(SOURCE / f'{target.stem}.c', target)
        else:
            ufs.compile_object(platform, SOURCE / f'{target.stem}.cpp', target, '-I', str(UNIXNU / 'kits/ArmSmmu4K'))
    objects.append(OUT / 'SensorTables.o')
    ufs.compile_core(sensor_tables(), objects[-1])
    objects.append(OUT / 'files.o')
    embed(files, objects[-1])
    archive = OUT / 'libGts7lCamera.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)
    print(archive)


if __name__ == '__main__':
    main()
