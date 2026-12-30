#!/usr/bin/env python3
"""编译 GPU 驱动，连同它使用的上游组件和本机的 GPU 固件，生成静态库。

上游组件：SM8250 的 kits/Sm8250Platform，UniXNU 的 kits/AdrenoFirmware、kits/ArmSmmu4K、kits/AdrenoPM4，
以及 drivers/Adreno740 里与芯片型号无关的部分（内存、地址空间、提交、用户接口、供 Metal 发现的 AGXAccelerator）。
AGXAccelerator 的父类 IOAcceleratorES 在预链接的 IOGPUFamily 里，没有符号，地址从内核缓存里找出并核对。
固件来自平板自己的分区备份 t870/firmware/gpu，不在仓库里；缺少时照样编译，驱动会在加载固件之前停下。
"""
import importlib.util
import json
import os
import struct
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(ROOT / 'scripts'), str(ROOT / 'kits/XnuPrelink')]
from kernel_target import TRIPLE, check_object  # noqa: E402

SOURCE = ROOT / 'kits/gts7lwifi/Gts7lGpu'
OUT = ROOT / 'build/gts7l-gpu'
UNIXNU = ROOT.parents[4]
KITS = {
    'Sm8250Platform': ('A650Gmu', 'A650GmuPower'),
    'AdrenoFirmware': ('AdrenoFirmware', 'AdrenoHfi', 'AdrenoHfiStartup', 'AdrenoHfiVotes'),
    'ArmSmmu4K': ('ArmSmmu4K', 'ArmSmmu4KAudit', 'ArmSmmu4KContext', 'ArmSmmu4KLive', 'ArmSmmu4KMmio', 'ArmSmmu4KProgram', 'ArmSmmu4KStreams',
                  'ArmSmmu4KTableMemory'),
    'AdrenoPM4': ('AdrenoPM4',),
}
# 上游驱动里只适用于 A740 的 NativeAdrenoRing 和 NativeAdrenoSmmuContext 换成 SOURCE 里的 A650Ring 和 A650SmmuContext
OWN = ('Gts7lGpu', 'GpuService', 'A650Ring', 'A650SmmuContext')
SHARED = ('NativeAdrenoAccelerator', 'NativeAdrenoClient', 'NativeAdrenoCpu', 'NativeAdrenoGpuContext', 'NativeAdrenoMemory', 'NativeAdrenoPool', 'NativeAdrenoPreempt',
          'NativeAdrenoPublish', 'NativeAdrenoSmmuMemory', 'NativeAdrenoSubmit', 'NativeAdrenoTimer', 'NativeAdrenoUserClient', 'NativeAdrenoVm')
FIRMWARE = {'gmu': 'a650_gmu.bin', 'sqe': 'a650_sqe.fw', 'zap': 'a650_zap.mdt', 'zap_segment': 'a650_zap.b02'}


FAMILY, ACCELERATOR = 'com.apple.iokit.IOGPUFamily', '15IOAcceleratorES'
SERVICE_SLOTS, INSTANCE_SIZE = 168, 136


def expect(condition, what):
    if not condition:
        raise SystemExit(f'与内核缓存不符：{what}')


def accelerator_base(ufs):
    """IOAcceleratorES 的构造函数、析构函数和元类（预链接之后的地址）。它只比 IOService 多出这几样，没有别的重载。"""
    cache, slide = ufs.kernelcache_and_slide()
    ufs.FAMILY = FAMILY
    family = ufs.Family(cache)
    service = struct.unpack(f'<{SERVICE_SLOTS}Q', family.read(family.address['__ZTV9IOService'] + 16, 8 * SERVICE_SLOTS))
    start, size = family.segments['__DATA_CONST']
    words = struct.unpack(f'<{size // 8}Q', family.read(start, size & ~7))
    base, code = family.words('__TEXT_EXEC')

    def constructors(table):
        """调用 IOService 的构造函数、再写入这张虚函数表的函数。"""
        for i in range(3, len(code) - 5):
            va = base + 4 * i
            if code[i] & 0x9f00001f == 0x90000008 and code[i + 1] & 0xffc003ff == 0x91000108 and code[i + 2] == 0xf9000008 and \
                    ufs.page(va, code[i]) + (code[i + 1] >> 10 & 0xfff) == table and code[i - 3:i - 1] == (0xa9bf7bfd, 0x910003fd) and \
                    '__ZN9IOServiceC2EPK11OSMetaClass' in family.imported(family.branch(va - 4)):
                yield va - 12

    # 析构函数两格和 getMetaClass 一格与 IOService 不同，其余 165 格相同
    tables = [i for i in range(2, len(words) - SERVICE_SLOTS) if words[i + 8:i + SERVICE_SLOTS] == service[8:] and words[i + 2:i + 7] == service[2:7]
              and words[i + 7] != service[7] and words[i - 1] == words[i - 2] == 0]
    at = ufs.only(tables, 'IOAcceleratorES 虚函数表')
    destructor, getter = words[at], words[at + 7]
    expect('__ZN9IOServiceD2Ev' in family.imported(family.branch(destructor)), '析构函数')
    a, add, ret = struct.unpack('<3I', family.read(getter, 12))
    expect(a & 0x9f00001f == 0x90000000 and add & 0xffc003ff == 0x91000000 and ret == 0xd65f03c0, 'getMetaClass')
    meta = ufs.page(getter, a) + (add >> 10 & 0xfff)
    makers = sorted(constructors(start + 8 * at))
    # C1 和 C2 是内容相同的两份
    expect(1 <= len(makers) <= 2, f'构造函数有 {len(makers)} 个')

    # 与上游对同一份系统的核对结果比较
    plan = json.loads((UNIXNU / 'scripts/data/ioaccelerator-base-abi.json').read_text())
    expect(plan['instance_bytes'] == INSTANCE_SIZE and not plan['operational_overrides'], '上游记录的类')
    expect(int(plan['metaclass'], 16) == meta + slide and int(plan['nondeleting_destructor'], 16) == destructor + slide and
           {int(va, 16) for va in plan['protected_compatible_constructor_aliases']} == {m + slide for m in makers}, '上游记录的地址')
    return {f'__ZN{ACCELERATOR}C2EPK11OSMetaClass': makers[0] + slide, f'__ZN{ACCELERATOR}D2Ev': destructor + slide,
            f'__ZN{ACCELERATOR}10gMetaClassE': meta + slide}


# 上游给内核自己的几块内存定的 GPU 地址低于 16 MiB，那里在 A740 上空着。A650 的片上缓存（GMEM）从地址 0 开始，
# GPU 写这些地址会写进片上缓存，完成标志就收不到。Linux 的内核地址空间同样从 16 MiB 开始
LOW_ADDRESSES = {'GpuSqeIova': 0x100000, 'GpuRingIova': 0x200000, 'GpuMemptrsIova': 0x300000, 'GpuPwrupIova': 0x301000, 'GpuScratchIova': 0x302000}
GMEM_ROOM = 0x1000000


def relocated_header(driver):
    """生成把上面几个地址上移 16 MiB 的 NativeAdrenoGpuContext.h。它和原文件用同一个防重复包含的宏，先包含的有效。"""
    text = (driver / 'NativeAdrenoGpuContext.h').read_text(encoding='utf-8')
    for name, address in LOW_ADDRESSES.items():
        old = f'{name}={address:#x}'
        if text.count(old) != 1 or not text[text.index(old) + len(old)] in ',\n':
            raise SystemExit(f'上游的 NativeAdrenoGpuContext.h 变了：找不到 {old}')
        text = text.replace(old, f'{name}={address + GMEM_ROOM:#x}')
    path = OUT / 'shared/NativeAdrenoGpuContext.h'
    path.parent.mkdir(exist_ok=True)
    path.write_text(text, encoding='utf-8')
    return path


def load(name):
    path = next(p for p in (HERE / name, Path(os.environ.get('UNIXNU_DEVICE', '')) / 'scripts' / name) if p.is_file())
    spec = importlib.util.spec_from_file_location(path.stem.replace('-', '_'), path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def kit(name):
    """组件的目录：先找 UniXNU 自己的，再找锁定版本的 SM8250 组件库。"""
    paths = [UNIXNU / 'kits' / name, *sorted((UNIXNU / 'out/feeds').glob(f'UniXNU-sm8250-common-*/kits/{name}'))]
    found = [p for p in paths if p.is_dir()]
    if len(found) != 1:
        raise SystemExit(f'组件 {name} 应当恰好有一份，找到 {len(found)} 份')
    return found[0]


def firmware(name):
    roots = [Path(os.environ[key]) / up for key, up in (('IPADOS', '.'), ('UNIXNU_DEVICE', '../..')) if os.environ.get(key)]
    return next((p for p in (root / 't870/firmware/gpu' / name for root in roots) if p.is_file()), None)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    platform, ufs = load('build-gts7l-platform.py'), load('build-gts7l-ufs.py')
    folders = {name: kit(name) for name in KITS}
    # 内核里没有标准库的头文件，组件只用到这几个函数
    (OUT / 'include').mkdir(exist_ok=True)
    (OUT / 'include/string.h').write_text(
        '#pragma once\n#include <stddef.h>\nvoid *memset(void *, int, size_t);\nvoid *memcpy(void *, const void *, size_t);\n')
    include = [flag for path in (OUT / 'include', *folders.values(), SOURCE) for flag in ('-I', str(path))]

    # 头文件目录里的 string.h 只给组件用，驱动使用内核自己的
    driver = UNIXNU / 'drivers/Adreno740'
    include_cpp = [*include[2:], '-I', str(driver)]
    context_header = relocated_header(driver)

    def cpp(source):
        target = OUT / f'{source.stem}.o'
        ufs.compile_object(platform, source, target, *include_cpp, '-include', str(SOURCE / 'Ios17.h'), '-include', str(context_header))
        return target

    def c(source):
        target = OUT / f'{source.stem}.o'
        subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-std=c11', '-Os', '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
                        '-mgeneral-regs-only', '-mkernel', '-Wall', '-Wextra', '-Werror', '-Wno-incompatible-sysroot', *include,
                        '-c', source, '-o', target], check=True)
        check_object(target.read_bytes(), target.name)
        return target

    sources = [SOURCE / f'{name}.c' for name in ('GpuStreams', 'GpuCore', 'GpuSpeed', 'SecureFirmware')] + [folders[name] / f'{file}.c' for name, files in KITS.items() for file in files]
    with ThreadPoolExecutor(8) as pool:
        jobs = [pool.submit(cpp, path) for path in [*(SOURCE / f'{name}.cpp' for name in OWN), *(driver / f'{name}.cpp' for name in SHARED)]]
        jobs += [pool.submit(c, path) for path in sources]
        objects = [job.result() for job in jobs]

    bindings = accelerator_base(ufs)
    used = {name for name, kind, _ in ufs.object_symbols((OUT / 'NativeAdrenoAccelerator.o').read_bytes())[1] if kind == 1 and ACCELERATOR in name}
    expect(used and used <= bindings.keys(), f'父类的符号 {sorted(used - bindings.keys())}')
    (OUT / 'bindings.S').write_text(''.join(f'.globl {name}\n.set {name}, {bindings[name]:#x}\n' for name in sorted(used)))
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot', '-c', OUT / 'bindings.S', '-o', OUT / 'bindings.o'], check=True)

    lines = ['.section __DATA,__const']
    for name, file in FIRMWARE.items():
        path = firmware(file)
        print(f'{file}：{path or "没有，驱动会在加载之前停下"}')
        lines += ['.p2align 4', f'.globl _gts7l_gpu_{name}_start', f'_gts7l_gpu_{name}_start:']
        lines += [f'.incbin "{path}"'] if path else []
        lines += [f'.globl _gts7l_gpu_{name}_end', f'_gts7l_gpu_{name}_end:', '.quad 0']
    (OUT / 'firmware.S').write_text('\n'.join(lines) + '\n')
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot', '-c', OUT / 'firmware.S', '-o', OUT / 'firmware.o'], check=True)

    archive = OUT / 'libGts7lGpu.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects, OUT / 'bindings.o', OUT / 'firmware.o'], check=True)
    # 供显示组件的编译脚本判断哪些可选接口已经有了
    exports = {name for path in objects for name, kind, _ in ufs.object_symbols(path.read_bytes())[1] if kind & 0xf == 0xf and not kind & 0x10}
    (OUT / 'exports.json').write_text(json.dumps(sorted(exports), indent=1) + '\n')
    print(f'{archive}：{len(objects)} 个文件，{len(exports)} 个公开符号')


if __name__ == '__main__':
    main()
