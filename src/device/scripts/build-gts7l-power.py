#!/usr/bin/env python3
"""编译按键、电池、时钟和温度的驱动，生成静态库。I2C 总线的代码在触摸驱动里，由它编译。"""
import importlib.util
import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HERE = Path(__file__).resolve().parent
SOURCE = ROOT / 'kits/gts7lwifi/Gts7lPower'
OUT = ROOT / 'build/gts7l-power'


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
    objects = [OUT / f'{name}.o' for name in ('PowerLogic', 'Gts7lPower', 'PowerOff', 'Spmi', 'Thermistors')]
    ufs.compile_core(SOURCE / 'PowerLogic.c', objects[0])
    for target in objects[1:]:
        ufs.compile_object(platform, SOURCE / f'{target.stem}.cpp', target)
    archive = OUT / 'libGts7lPower.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)
    print(archive)


if __name__ == '__main__':
    main()
