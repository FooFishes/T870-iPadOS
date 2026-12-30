#!/usr/bin/env python3
"""编译 Wi-Fi 驱动：Linux 的 ath11k、mac80211、cfg80211 和 MHI，上游组件 Ath12kWifi 的适配层，以及本机的平台代码。

Linux 的源码由上游组件按固定版本下载（tools/fetch-sources.sh、tools/prepare.sh），不在本仓库里。组件放在 UniXNU 旁边的
Ath12kWifi 目录，或者用环境变量 ATH12K_WIFI 指定。
组件自带的清单是给 ath12k 的，这里把其中的芯片驱动换成 ath11k。
网卡固件来自平板自己的分区备份 t870/firmware/wifi/qca6390，同样不在仓库里。
组件或固件缺少任何一样就停下。只测试其余部分时用环境变量 WIRELESS=none，这时只生成一个空的入口。
"""
import hashlib
import importlib.util
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(ROOT / 'scripts')]
from kernel_target import TRIPLE, check_object  # noqa: E402

SOURCE = ROOT / 'kits/gts7lwifi/Gts7lWifi'
OUT = ROOT / 'build/gts7l-wifi'
UNIXNU = ROOT.parents[4]
COMPONENT = Path(os.environ.get('ATH12K_WIFI') or UNIXNU.parent / 'Ath12kWifi')
FIRMWARE = {'amss': 'amss20.bin', 'm3': 'm3.bin', 'board': 'bdwlan.elf', 'regdb': 'regdb.bin'}
ATH11K = ('ce', 'core', 'dbring', 'dp', 'dp_rx', 'dp_tx', 'fw', 'hal', 'hal_rx', 'hal_tx', 'htc', 'hw', 'mac', 'mhi', 'p2p', 'pci', 'pcic', 'peer',
          'qmi', 'reg', 'wmi')
# XNU 里有同名而内容不同的函数
RENAMED = ('sock_release', 'aes_encrypt')
# 换成 WifiModule.c 的，以及只给 WCN7850 用的
REPLACED = {'src/nw_wifi.c', 'src/nw_debug.c', 'src/nw_mhi.c'}
# 对 ath11k 源码的改动：文件名、原文、换成的内容
CHANGES = {
    # 管理帧由一个后台任务发送。适配层只有一个线程，mac80211 断开网络时持有锁，这期间不运行其他后台任务，
    # 断开的通知发不出去，等待发送完成的 3 次各 5 秒全部超时。先让这个任务运行，再等待
    'mac.c': ('\tif (drop)\n\t\treturn;\n\n\tath11k_mac_flush_tx_complete(ar);',
              '\tif (drop)\n\t\treturn;\n\n\tflush_work(&ar->wmi_mgmt_tx_work);\n\tath11k_mac_flush_tx_complete(ar);'),
}
FOLDERS = {'mac80211': 'out/mac80211', 'cfg80211': 'out/cfg80211', 'crypto': 'out/crypto', 'generated': 'out', 'mhi': 'out/mhi-src', 'qmi': 'out/os-src'}


def load(name):
    path = next(p for p in (HERE / name, Path(os.environ.get('UNIXNU_DEVICE', '')) / 'scripts' / name) if p.is_file())
    spec = importlib.util.spec_from_file_location(path.stem.replace('-', '_'), path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def clang(source, target, *flags):
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Os', '-ffreestanding', '-fno-stack-protector', '-mgeneral-regs-only', '-mkernel',
                    '-Wno-incompatible-sysroot', *flags, '-c', source, '-o', target], check=True)
    check_object(target.read_bytes(), target.name)
    return target


def firmware(name):
    roots = [Path(os.environ[key]) / up for key, up in (('IPADOS', '.'), ('UNIXNU_DEVICE', '../..')) if os.environ.get(key)]
    return next((p for p in (root / 't870/firmware/wifi/qca6390' / name for root in roots) if p.is_file() and p.stat().st_size), None)


def missing():
    parts = [] if (COMPONENT / 'out/mac80211').is_dir() else [f'上游组件 {COMPONENT}']
    return parts + [f'网卡固件 t870/firmware/wifi/qca6390/{file}' for file in FIRMWARE.values() if not firmware(file)]


def driver_tree():
    """ath11k 的源码目录：原文件的链接，加上空的跟踪点和 CHANGES 里的改动。"""
    linux = COMPONENT / 'deps/linux/drivers/net/wireless/ath'
    tree = OUT / 'driver/ath11k'
    tree.mkdir(parents=True, exist_ok=True)
    names, kept = set(), {'trace.h'}
    for path in [*sorted((linux / 'ath11k').glob('*.[ch]')), linux / 'spectral_common.h']:
        link = tree / path.name if path.parent.name == 'ath11k' else tree.parent / path.name
        names |= set(re.findall(r'trace_ath11k_\w+', path.read_text()))
        if path.parent.name == 'ath11k' and path.name in CHANGES:
            before, after = CHANGES[path.name]
            source = path.read_text()
            if source.count(before) != 1:
                raise SystemExit(f'{path.name} 和预期不同，不能修改')
            link.unlink(missing_ok=True)
            link.write_text(source.replace(before, after))
        elif path.name != 'trace.h' and not (link.is_symlink() and link.readlink() == path):   # 组件换了位置时要重新链接
            link.unlink(missing_ok=True)
            link.symlink_to(path)
        kept.add(path.name)
    for path in tree.iterdir():          # 上游已经没有的文件
        if path.name not in kept:
            path.unlink()
    lines = ['#pragma once', *(f'#define {name}(...) {"0" if name.endswith("_enabled") else "((void)0)"}' for name in sorted(names))]
    text = '\n'.join(lines) + '\n'
    if not (tree / 'trace.h').is_file() or (tree / 'trace.h').read_text() != text:
        (tree / 'trace.h').write_text(text)
    return tree


def linux_sources(tree):
    for line in (COMPONENT / 'tools/sources.txt').read_text().splitlines():
        line = line.strip()
        if not line or line.startswith('#') or line in REPLACED or line.startswith('ath12k:'):
            continue
        kind, _, name = line.rpartition(':')
        # 组件给 WCN7850 的启动过程加了一步，ath11k 使用原来的
        yield COMPONENT / 'deps/linux/drivers/bus/mhi/host/boot.c' if line == 'mhi:boot.c' else COMPONENT / FOLDERS[kind] / name if kind else COMPONENT / name
    yield from (tree / f'{name}.c' for name in ATH11K)


def folders_of(source):
    """某个源文件另外需要的头文件目录，与组件自己的检查脚本相同。"""
    kind, name, out = source.parent.name, source.name, COMPONENT / 'out'
    yield source.parent
    if kind == 'host':
        yield out / 'mhi-src'
    if kind == 'crypto' or name == 'nw_crypto_mac80211.c':
        yield from (COMPONENT / 'shim/crypto', out / 'crypto')
    if name in ('nw_fils.c', 'nw_crypto_mac80211.c'):
        yield out / 'mac80211'
    if name.startswith('nw_cfg80211_'):
        yield out / 'cfg80211'


class Inputs:
    """判断目标文件是否要重新编译。每个目标记下编译器列出的全部输入（源文件和实际用到的头文件，来自 -MD）和它自己的摘要，
    任何一个的内容变了，或者目标不见了、被截断了，就重新编译；参数、编译器或者目录里的文件名变了，全部重新编译。"""

    def __init__(self, *common):
        self.common, self.seen = '\0'.join(map(str, common)), {}

    def content(self, path):
        if path not in self.seen:
            try:
                self.seen[path] = hashlib.sha256(Path(path).read_bytes()).hexdigest()
            except OSError:
                self.seen[path] = 'missing'
        return self.seen[path]

    def key(self, target, flags):
        """目标的输入合成的摘要。没有编译过时返回 None。"""
        listing = target.with_suffix('.d')
        if not target.is_file() or not listing.is_file():
            return None
        names = re.findall(r'(?:\\.|\S)+', listing.read_text().partition(':')[2].replace('\\\n', ' '))
        paths = sorted({re.sub(r'\\(.)', r'\1', name).replace('$$', '$') for name in names})
        lines = [self.common, *map(str, flags), *(f'{path} {self.content(path)}' for path in paths)]
        return hashlib.sha256('\0'.join(lines).encode()).hexdigest()

    def stamp(self, target, flags):
        key = self.key(target, flags)
        return key and f'{key} {hashlib.sha256(target.read_bytes()).hexdigest()}'

    def current(self, target, flags):
        stamp, saved = self.stamp(target, flags), target.with_suffix('.key')
        return stamp is not None and saved.is_file() and saved.read_text() == stamp


def linux_objects():
    tree = driver_tree()
    resources = subprocess.run(['xcrun', 'clang', '-print-resource-dir'], capture_output=True, text=True, check=True).stdout.strip()
    common = [*(f'-D{name}=nw_{name}' for name in RENAMED), '-nostdinc', '-isystem', COMPONENT / 'shim/libc', '-isystem', f'{resources}/include', '-std=gnu11', '-w', '-fno-strict-aliasing', '-fwrapv',
              '-fno-builtin', '-fno-common', '-ffunction-sections', '-Wno-incompatible-pointer-types', '-DCONFIG_CFG80211=1', '-DCONFIG_MAC80211=1',
              '-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0', '-DCONFIG_MAC80211_RC_DEFAULT=""', '-DCONFIG_ATH11K_DEBUG', '-include', 'lx_pci.h', '-I', COMPONENT / 'shim/include', '-I', COMPONENT / 'include', '-I', COMPONENT / 'src',
              '-I', COMPONENT / 'out/pinned', '-I', COMPONENT / 'out']
    own = ['-include', SOURCE / 'include/ath11k_extra.h', '-I', SOURCE / 'include', '-I', tree]
    folder = OUT / 'linux'
    folder.mkdir(exist_ok=True)

    # 这些文件很少变化，没有变的不重新编译。增加或删除头文件可能改变找到的是哪一个，所以文件名也算
    compiler = subprocess.run(['xcrun', 'clang', '--version'], capture_output=True, text=True, check=True).stdout
    listing = sorted(str(path) for base in (COMPONENT, SOURCE / 'include') for path in base.rglob('*.h'))
    inputs = Inputs(*common, *own, TRIPLE, compiler, Path(__file__).read_text(), *listing)

    def compile_one(source):
        target = folder / f'{source.parent.name}-{source.stem}.o'
        # 与系统自带的同名函数区分
        rename = [f'-Daes_siv_{way}=nw_aes_siv_{way}' for way in ('encrypt', 'decrypt')] if source.name == 'aes-siv.c' else []
        flags = [source, *rename, *(own if source.parent == tree else []), *(flag for path in folders_of(source) for flag in ('-I', path))]
        if not inputs.current(target, flags):
            stamp, partial = target.with_suffix('.key'), target.with_suffix('.partial')
            stamp.unlink(missing_ok=True)
            clang(source, partial, *flags[1:], *common, '-MD', '-MF', target.with_suffix('.d'))
            partial.rename(target)
            stamp.write_text(inputs.stamp(target, flags))
        return target

    sources = list(linux_sources(tree))
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        objects = list(pool.map(compile_one, sources))
    if len(set(objects)) != len(objects):
        raise SystemExit('两个源文件的目标文件重名')
    for path in folder.iterdir():        # 不再编译的文件留下的
        if path.with_suffix('.o') not in objects:
            path.unlink()
    module = clang(SOURCE / 'WifiModule.c', OUT / 'WifiModule.o', *common, *own, '-Wall', '-Wextra')
    own = [clang(SOURCE / f'{name}.c', OUT / f'{name}.o', *common, '-Wall', '-Wextra') for name in ('WifiStation', 'WifiKeys', 'WifiSystem')]
    return [*objects, module, *own]


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    platform, ufs = load('build-gts7l-platform.py'), load('build-gts7l-ufs.py')
    archive = OUT / 'libGts7lWifi.a'
    archive.unlink(missing_ok=True)
    wireless = os.environ.get('WIRELESS') != 'none'
    if wireless and (parts := missing()):
        raise SystemExit(f'没有 {"、".join(parts)}。不要无线时写 WIRELESS=none')
    ufs.compile_object(platform, SOURCE / 'NetworkStack.cpp', OUT / 'NetworkStack.o')
    if not wireless:
        print('WIRELESS=none，不包含 Wi-Fi 驱动')
        (OUT / 'none.c').write_text('void gts7l_wifi_start(void) {}\n')
        subprocess.run(['xcrun', 'ar', 'rcs', archive, clang(OUT / 'none.c', OUT / 'none.o'), OUT / 'NetworkStack.o'], check=True)
        return

    objects = linux_objects()
    ufs.compile_core(SOURCE / 'WifiMemory.c', OUT / 'WifiMemory.o')
    smmu = UNIXNU / 'kits/ArmSmmu4K'
    ufs.compile_object(platform, SOURCE / 'Gts7lWifi.cpp', OUT / 'Gts7lWifi.o', '-I', str(smmu), '-I', str(COMPONENT / 'include'))
    ufs.compile_object(platform, SOURCE / 'WifiInterface.cpp', OUT / 'WifiInterface.o', '-I', str(COMPONENT / 'include'))
    lines = ['.section __DATA,__const']
    for name, file in FIRMWARE.items():
        path = firmware(file)
        print(f'{file}：{path}')
        lines += ['.p2align 4', f'.globl _gts7l_wifi_{name}_start', f'_gts7l_wifi_{name}_start:', f'.incbin "{path}"',
                  f'.globl _gts7l_wifi_{name}_end', f'_gts7l_wifi_{name}_end:', '.quad 0']
    (OUT / 'firmware.S').write_text('\n'.join(lines) + '\n')
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot', '-c', OUT / 'firmware.S', '-o', OUT / 'firmware.o'], check=True)
    objects += [OUT / f'{name}.o' for name in ('WifiMemory', 'Gts7lWifi', 'WifiInterface', 'NetworkStack', 'firmware')]
    subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)

    # 适配层自己提供 Linux 的接口。重名和缺少的符号在这里报告，比链接内核时的错误容易看懂
    defined, wanted = {}, set()
    for path in objects:
        for name, kind, _ in ufs.object_symbols(path.read_bytes())[1]:
            if kind & 0xe0 or not kind & 1:
                continue
            if kind & 0xe:
                defined.setdefault(name, []).append(path.name)
            else:
                wanted.add(name)
    twice = {name: paths for name, paths in defined.items() if len(paths) > 1}
    if twice:
        raise SystemExit(f'重复定义：{twice}')
    outside = sorted(wanted - defined.keys())
    (OUT / 'imports.txt').write_text('\n'.join(outside) + '\n')
    print(f'{archive}：{len(objects)} 个文件，{len(outside)} 个外部符号')


if __name__ == '__main__':
    main()
