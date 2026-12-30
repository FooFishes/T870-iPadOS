#!/usr/bin/env python3
"""编译手写笔和保护壳的驱动，生成静态库。HID 设备和 I2C 总线的代码在触摸驱动里，由它编译。

驱动直接改写 IOHIDEvent 里的数字化仪数据，这里核对写入这些字段的系统代码，任何一条指令不同就停止。
"""
import importlib.util
import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HERE = Path(__file__).resolve().parent
SOURCE = ROOT / 'kits/gts7lwifi/Gts7lPen'
OUT = ROOT / 'build/gts7l-pen'

# 说明 -> (地址，预链接之前的；指令)
LAYOUT = {
    '创建数字化仪事件：大小、类型、触点类型、压力': (
        0xfffffff005afc3fc,
        'e00313aa010d8052b6fbff97a0030036aa274329ac2f42292d010032680a40f90e0081526e2200f96e0180527b1a00f96d4a00b9'
        '298100325f03007129118d1a0ea500291f2900b919d5032918590229141900b9173106290b290729bf0a0071c1010054'),
    '带方位角的事件：方向类型 1、倾角、方位角': (
        0xfffffff005afc530, 'e00000b4080840f9a80000b4aaa743292b0080520b290829094900b9'),
}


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
    ufs.FAMILY = 'com.apple.iokit.IOHIDFamily'
    family = ufs.Family(ufs.kernelcache_and_slide()[0])
    for name, (address, code) in LAYOUT.items():
        if family.read(address, len(code) // 2).hex() != code:
            raise SystemExit(f'与内核缓存不符：{name}')
    logic, driver = OUT / 'PenLogic.o', OUT / 'Gts7lPen.o'
    ufs.compile_core(SOURCE / 'PenLogic.c', logic)
    ufs.compile_object(platform, SOURCE / 'Gts7lPen.cpp', driver)
    archive = OUT / 'libGts7lPen.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, logic, driver], check=True)
    print(archive)


if __name__ == '__main__':
    main()
