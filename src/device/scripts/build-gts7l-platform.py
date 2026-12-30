#!/usr/bin/env python3
"""编译本机的内核模块，生成静态库。编译参数取自 XNU 自己的 IOKit 源文件，保证 ABI 一致。"""
from pathlib import Path
import json
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
from kernel_target import TRIPLE, check_object  # noqa: E402

RECORD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'


def compile_command(source, target):
    record = json.loads(RECORD.read_text().strip().rstrip(','))
    arguments = iter(record['arguments'])
    command = []
    for argument in arguments:
        if argument == record['file']:
            command.append(str(source))
        elif argument == '-o':
            next(arguments)
            command += ['-o', str(target)]
        elif argument == '-Xclang':
            value = next(arguments)
            if not value.startswith('-W'):
                command += [argument, value]
        elif not argument.startswith('-W'):
            command.append(argument)
    # 上游头文件自身有这几类警告
    command += ['-Wall', '-Werror', '-Wno-c99-designator', '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
                '-I', str(ROOT / '.cache/xnu-work/osfmk')]
    return command, record['directory']


def main():
    out = ROOT / 'build/gts7l-platform'
    out.mkdir(parents=True, exist_ok=True)
    objects = []
    for name in ('Gts7lPlatform', 'CpuFrequency', 'Performance', 'SchedulerTest', 'KernelFile', 'LastLog', 'Shutdown', 'SwapFile', 'SyscallTrace', 'Watchdog'):
        target = out / f'{name}.o'
        # 设备层的 package/ 在构建目录里是 kits/<kit>
        command, directory = compile_command(ROOT / f'kits/gts7lwifi/Gts7lPlatform/{name}.cpp', target)
        subprocess.run(command, cwd=directory, check=True)
        check_object(target.read_bytes(), target.name)
        objects.append(target)
    # 不接触硬件的 C 代码，在电脑上也能测试
    for name in ('CpuGovernor', 'LastRecord', 'ShutdownLogic'):
        target = out / f'{name}.o'
        subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-std=c11', '-Os', '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
                        '-mgeneral-regs-only', '-mkernel', '-Wall', '-Wextra', '-Werror', '-Wno-incompatible-sysroot',
                        '-c', ROOT / f'kits/gts7lwifi/Gts7lPlatform/{name}.c', '-o', target], check=True)
        check_object(target.read_bytes(), target.name)
        objects.append(target)
    archive = out / 'libGts7lPlatform.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)
    print(archive)


if __name__ == '__main__':
    main()
