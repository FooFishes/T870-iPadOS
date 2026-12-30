#!/usr/bin/env python3
"""编译协处理器驱动，连同两颗处理器的固件和传感器配置，生成静态库。

固件来自平板自己的分区备份 t870/firmware/{slpi,adsp}，传感器配置来自 vendor 分区的 etc/sensors，放在 t870/firmware/dsp。
都不在仓库里；缺少时照样编译，驱动会在需要它们之前停下。
环境变量 GTS7L_DSP_FIRMWARE 指定放进哪些：slpi、adsp、files，用逗号隔开。默认都不放，因为 boot 镜像会大约 15 MB；第 3 级起需要。
"""
import importlib.util
import os
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HERE = Path(__file__).resolve().parent
SOURCE = ROOT / 'kits/gts7lwifi/Gts7lDsp'
OUT = ROOT / 'build/gts7l-dsp'
sys.path.insert(0, str(ROOT / 'scripts'))
from kernel_target import TRIPLE  # noqa: E402

HEADER = 255  # .mdt 在合并文件里的编号，见 DspImage.h
# 固件的配置按机型和芯片选择，它从这些文件读取。数值来自平板的设备树（MTP，板级 revision 7）和 SM8250 的编号 356
DEVICE = {
    '/sys/devices/soc0/hw_platform': 'MTP', '/sys/devices/soc0/soc_id': '356', '/sys/devices/soc0/platform_version': '7',
    '/sys/devices/soc0/platform_subtype': 'Unknown', '/sys/devices/soc0/platform_subtype_id': '0', '/sys/class/sensors/ssc_core/ssc_hw_rev': '7',
}


def load(name):
    """设备层的脚本在构建目录和仓库里都可能存在。"""
    path = next(p for p in (HERE / name, Path(os.environ.get('UNIXNU_DEVICE', '')) / 'scripts' / name) if p.is_file())
    spec = importlib.util.spec_from_file_location(path.stem.replace('-', '_'), path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def firmware(name):
    roots = [Path(os.environ[key]) / up for key, up in (('IPADOS', '.'), ('UNIXNU_DEVICE', '../..')) if os.environ.get(key)]
    return next((p for p in (root / 't870/firmware' / name for root in roots) if p.is_dir()), None)


def aligned(data):
    return data + bytes(-len(data) % 4)


def image(name):
    """一颗处理器的固件：.mdt 和各个 .bNN 合成一个文件，前面是编号、位置、长度的表。"""
    folder = firmware(name)
    if not folder or not (folder / f'{name}.mdt').is_file():
        return b''
    files = {HEADER: (folder / f'{name}.mdt').read_bytes()}
    files |= {int(p.suffix[2:]): p.read_bytes() for p in sorted(folder.glob(f'{name}.b[0-9][0-9]'))}
    table, body, at = struct.pack('<I', len(files)), b'', 4 + 12 * len(files)
    for number, data in files.items():
        table += struct.pack('<3I', number, at + len(body), len(data))
        body += aligned(data)
    return table + body


def settings():
    """传感器处理器能打开的只读文件，格式见 DspFiles.h。"""
    folder = firmware('dsp')
    if not folder or not (folder / 'sns_reg_config').is_file():
        return b''
    files = {f'/vendor/etc/sensors/{p.relative_to(folder).as_posix()}': p.read_bytes() for p in (folder / 'sns_reg_config', *sorted((folder / 'config').glob('*.json')))}
    files |= {path: f'{value}\n'.encode() for path, value in DEVICE.items()}
    return b''.join(struct.pack('<2I', len(path), len(data)) + aligned(path.encode()) + aligned(data) for path, data in files.items())


def embed():
    lines = ['.section __DATA,__const']
    wanted = os.environ.get('GTS7L_DSP_FIRMWARE', '').split(',')
    for name, read in (('slpi', lambda: image('slpi')), ('adsp', lambda: image('adsp')), ('files', settings)):
        data = read() if name in wanted else b''
        print(f'{name}：{len(data) or "没有，驱动会在需要它之前停下"}')
        path = OUT / f'{name}.bin'
        path.write_bytes(data)
        lines += ['.p2align 4', f'.globl _gts7l_dsp_{name}_start', f'_gts7l_dsp_{name}_start:']
        lines += [f'.incbin "{path}"'] if data else []
        lines += [f'.globl _gts7l_dsp_{name}_end', f'_gts7l_dsp_{name}_end:', '.quad 0']
    (OUT / 'firmware.S').write_text('\n'.join(lines) + '\n')
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot', '-c', OUT / 'firmware.S', '-o', OUT / 'firmware.o'], check=True)
    return OUT / 'firmware.o'


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    platform, ufs = load('build-gts7l-platform.py'), load('build-gts7l-ufs.py')
    objects = [embed()]
    include = ('-I', str(ROOT.parents[4] / 'kits/ArmSmmu4K'))
    for path in sorted(SOURCE.glob('*.c*')):
        target = OUT / f'{path.stem}.o'
        objects.append(target)
        if path.suffix == '.c':
            ufs.compile_core(path, target)
        else:
            ufs.compile_object(platform, path, target, *include)
    archive = OUT / 'libGts7lDsp.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)
    print(archive)


if __name__ == '__main__':
    main()
