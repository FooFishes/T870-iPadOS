#!/usr/bin/env python3
"""编译运动和光线传感器的系统接口，生成静态库。"""
import importlib.util
import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HERE = Path(__file__).resolve().parent
SOURCE = ROOT / 'kits/gts7lwifi/Gts7lMotion'
OUT = ROOT / 'build/gts7l-motion'


def load(name):
    """设备层的脚本在构建目录和仓库里都可能存在。"""
    path = next(p for p in (HERE / name, Path(os.environ.get('UNIXNU_DEVICE', '')) / 'scripts' / name) if p.is_file())
    spec = importlib.util.spec_from_file_location(path.stem.replace('-', '_'), path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    platform, ufs = load('build-gts7l-platform.py'), load('build-gts7l-ufs.py')
    objects = []
    for path in sorted(SOURCE.glob('*.c*')):
        target = OUT / f'{path.stem}.o'
        objects.append(target)
        if path.suffix == '.c':
            ufs.compile_core(path, target)
        else:
            ufs.compile_object(platform, path, target)
    archive = OUT / 'libGts7lMotion.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)
    print(archive)


if __name__ == '__main__':
    main()
