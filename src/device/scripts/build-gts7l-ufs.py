#!/usr/bin/env python3
"""编译本机的 UFS 驱动，并把它的父类绑定到预链接的 IOStorageFamily。

IOBlockStorageDevice 的代码在系统自带的 IOStorageFamily 里，那里没有符号，地址要自己找：
  1. 用苹果公开的源码编译一份参照目标文件，得到虚函数表每一格对应的函数名（只用来读，不链接）；
  2. 参照表里由内核提供的函数在内核缓存中有符号，用它们在 IOStorageFamily 的数据段里定位真正的虚函数表；
  3. 从表里读出其余函数，再找出构造、析构函数和元类，并核对类的大小。
任何一步的结果不唯一就停止。
"""
from pathlib import Path
import json
import struct
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[1]
HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(ROOT / 'scripts'), str(ROOT / 'kits/XnuPrelink'), str(HERE)]
import importlib.util  # noqa: E402
import os  # noqa: E402
import native_prelink as np  # noqa: E402
from kernel_target import TRIPLE, check_object  # noqa: E402

SOURCE = ROOT / 'kits/gts7lwifi/Gts7lUfs'
OUT = ROOT / 'build/gts7l-ufs'
CLASS = '20IOBlockStorageDevice'
FAMILY = 'com.apple.iokit.IOStorageFamily'
CLASS_SIZE = 0x90


def platform_recipe():
    path = next(p for p in (HERE / 'build-gts7l-platform.py', Path(os.environ.get('UNIXNU_DEVICE', '')) / 'scripts/build-gts7l-platform.py')
                if p.is_file())
    spec = importlib.util.spec_from_file_location('gts7l_platform', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def compile_object(recipe, source, target, *extra):
    command, directory = recipe.compile_command(source, target)
    subprocess.run([*command, '-I', str(ROOT / 'build/storage-abi/include'), *extra], cwd=directory, check=True)
    check_object(target.read_bytes(), target.name)


def compile_core(source, target):
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-std=c11', '-Os', '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
                    '-mgeneral-regs-only', '-mkernel', '-Wall', '-Wextra', '-Werror', '-Wno-incompatible-sysroot',
                    '-c', source, '-o', target], check=True)
    check_object(target.read_bytes(), target.name)


def object_symbols(data):
    image = np.macho(data)
    at = next(offset for command, offset, _ in image['commands'] if command == 2)
    table, count, strings, _ = struct.unpack_from('<4I', data, at + 8)
    result = []
    for i in range(count):
        name, kind, _, _, value = struct.unpack_from('<IBBHQ', data, table + 16 * i)
        result.append((data[strings + name:data.index(b'\0', strings + name)].decode(), kind, value))
    return image, result


def vtable_names(data, symbol):
    """虚函数表各格指向的符号，跳过开头的两个字。"""
    image, symbols = object_symbols(data)
    start = next(value for name, _, value in symbols if name == symbol) + 16
    pointers = {}
    for section in (s for segment in image['segments'] for s in segment['sections']):
        offset, count = struct.unpack_from('<II', data, section['command_offset'] + 56)
        if section['va'] <= start < section['va'] + section['size']:
            for i in range(count):
                address, word = struct.unpack_from('<II', data, offset + 8 * i)
                if word >> 27 & 1 and word >> 28 == 0 and word >> 25 & 3 == 3:
                    pointers[section['va'] + address] = symbols[word & 0xffffff][0]
    names = []
    while start + 8 * len(names) in pointers:
        names.append(pointers[start + 8 * len(names)])
    return names


def only(items, what):
    items = list(items)
    if len(items) != 1:
        raise SystemExit(f'{what}：找到 {len(items)} 个，应当只有 1 个')
    return items[0]


class Family:
    """内核缓存里的 IOStorageFamily。"""

    def __init__(self, path):
        self.data = path.read_bytes()
        self.image = np.macho(self.data)
        self.names = np.exports(self.data, self.image)
        self.address = {name: va for va, names in self.names.items() for name in names}
        info = next(s for s in self.image['segments'] if s['name'] == '__PRELINK_INFO')
        plist = np.unserialize_xml(self.read(info['va'], info['filesize']))
        entry = only((e for e in plist['_PrelinkInfoDictionary'] if e['CFBundleIdentifier'] == FAMILY), FAMILY)
        module = np.macho(self.data, np.backed_offset(self.image['segments'], entry['_PrelinkExecutableLoadAddr'], 32, len(self.data)))
        self.segments = {s['name']: (s['va'], s['size']) for s in module['segments']}

    def read(self, va, length):
        at = np.backed_offset(self.image['segments'], va, length, len(self.data))
        return self.data[at:at + length]

    def words(self, name):
        va, size = self.segments[name]
        return va, struct.unpack(f'<{size // 4}I', self.read(va, size & ~3))

    def in_text(self, va):
        start, size = self.segments['__TEXT_EXEC']
        return start <= va < start + size

    def branch(self, va):
        word, = struct.unpack('<I', self.read(va, 4))
        if word & 0x7c000000 != 0x14000000:
            return None
        return va + ((word & 0x3ffffff ^ 0x2000000) - 0x2000000) * 4

    def imported(self, va):
        """adrp/ldr/br 跳板最终到达的内核函数名。"""
        if va is None or not self.in_text(va):
            return []
        a, load, jump = struct.unpack('<3I', self.read(va, 12))
        if a & 0x9f00001f != 0x90000010 or load & 0xffc003ff != 0xf9400210 or jump != 0xd61f0200:
            return []
        target, = struct.unpack('<Q', self.read(page(va, a) + (load >> 10 & 0xfff) * 8, 8))
        return self.names.get(target, [])


def page(va, adrp):
    immediate = (adrp >> 5 & 0x7ffff) << 2 | adrp >> 29 & 3
    return (va & ~0xfff) + ((immediate ^ 0x100000) - 0x100000 << 12)


def locate(family, methods):
    known = {i: family.address[name] for i, name in enumerate(methods) if name in family.address}
    if len(known) < 100:
        raise SystemExit('参照虚函数表与内核缓存对不上')
    start, size = family.segments['__DATA_CONST']
    blob = family.read(start, size)
    tables = []
    for at in range(0, size - 8 * (len(methods) + 2) + 1, 8):
        entries = struct.unpack_from(f'<{len(methods) + 2}Q', blob, at)
        if entries[0] == entries[1] == 0 and all(entries[i + 2] == va for i, va in known.items()):
            tables.append((start + at, entries[2:]))
    table, entries = only(tables, 'IOBlockStorageDevice 虚函数表')
    if any(not family.in_text(va) for i, va in enumerate(entries) if i not in known):
        raise SystemExit('虚函数表里有不属于 IOStorageFamily 的函数')
    found = {name: va for name, va in zip(methods, entries) if name not in family.address}

    # 受保护的构造函数：调用 IOService 的构造函数，再写入虚函数表地址
    base, code = family.words('__TEXT_EXEC')
    constructors = []
    for i in range(len(code) - 5):
        if code[i] & 0x9f00001f == 0x90000008 and code[i + 1] & 0xffc003ff == 0x91000108 and code[i + 2] == 0xf9000008:
            va = base + 4 * i
            if page(va, code[i]) + (code[i + 1] >> 10 & 0xfff) == table + 16:
                call = va - 4
                if code[i - 3:i - 1] == (0xa9bf7bfd, 0x910003fd) and '__ZN9IOServiceC2EPK11OSMetaClass' in family.imported(family.branch(call)):
                    constructors.append(va - 12)
    found[f'__ZN{CLASS}C2EPK11OSMetaClass'] = only(constructors, '构造函数')

    # 抽象类的 D1/D0 是陷阱指令；真正的 D2 在它们前面，直接跳到 IOService 的析构函数
    if any(family.read(va, 4) != struct.pack('<I', 0xd4200020) for va in entries[:2]):
        raise SystemExit('析构函数的形式与预期不同')
    destructor = entries[0] - 4
    if '__ZN9IOServiceD2Ev' not in family.imported(family.branch(destructor)):
        raise SystemExit('析构函数没有跳到 IOService')
    found[f'__ZN{CLASS}D2Ev'] = destructor

    getter = entries[methods.index(f'__ZNK{CLASS}12getMetaClassEv')]
    a, add, ret = struct.unpack('<3I', family.read(getter, 12))
    if a & 0x9f00001f != 0x90000000 or add & 0xffc003ff != 0x91000000 or ret != 0xd65f03c0:
        raise SystemExit('getMetaClass 的形式与预期不同')
    meta = page(getter, a) + (add >> 10 & 0xfff)
    found[f'__ZN{CLASS}10gMetaClassE'] = meta
    found[f'__ZTV{CLASS}'] = table

    # 注册元类时传入的类大小，应与公开头文件一致，否则子类的成员会和父类重叠
    sizes = set()
    for i in range(12, len(code) - 12):
        if code[i] & 0x9f00001f == 0x90000000 and code[i + 1] & 0xffc003ff == 0x91000000 and \
                page(base + 4 * i, code[i]) + (code[i + 1] >> 10 & 0xfff) == meta:
            # 只看这一次调用的参数：上一条跳转之后，到下一条跳转为止
            is_call = [w & 0x7c000000 == 0x14000000 or w == 0xd65f03c0 for w in code[i - 12:i + 12]]
            first = i - 12 + max((k + 1 for k in range(12) if is_call[k]), default=0)
            last = i - 12 + min((k for k in range(12, 24) if is_call[k]), default=12)
            sizes |= {w >> 5 & 0xffff for w in code[first:last] if w & 0xffe0001f == 0x52800003}
    if sizes != {CLASS_SIZE}:
        raise SystemExit(f'IOBlockStorageDevice 的大小是 {[hex(s) for s in sizes]}，应为 {CLASS_SIZE:#x}')
    return found


def kernelcache_and_slide():
    """内核缓存和预链接偏移。UNIXNU_KERNELCACHE、UNIXNU_PRELINK_SLIDE 可以覆盖。"""
    cache = os.environ.get('UNIXNU_KERNELCACHE')
    paths = [Path(cache)] if cache else sorted((ROOT / p for p in ('out/ipsw', '../../../../ipsw')), key=str)
    if not cache:
        paths = [f for p in paths if p.is_dir() for f in p.resolve().glob('21H461/kernelcache.decompressed')]
    if not paths:
        raise SystemExit('找不到 kernelcache.decompressed')
    profile = next((p for p in (ROOT / 'profiles', ROOT / '../../../../../profiles') if (p / 'os/ipados-17.7.11-21H461/profile.toml').is_file()), None)
    if profile is None:
        raise SystemExit('找不到系统配置 profile.toml')
    text = tomllib.loads((profile / 'os/ipados-17.7.11-21H461/profile.toml').read_text())

    def slides(value):
        if isinstance(value, dict):
            for key, inner in value.items():
                if key == 'slide':
                    yield int(str(inner), 0)
                else:
                    yield from slides(inner)
    return paths[0], only(set(slides(text)), '预链接偏移')


def app_image():
    """App Cryptex 的镜像和它的信任列表，由 src/kernel/build.sh 从 Apple 的 IPSW 取出。没有时返回 None，系统照常启动，只是缺 Safari 的后台组件。"""
    paths = [p / '21H461' / 'app-cryptex.dmg' for p in (ROOT / 'out/ipsw', ROOT / '../../../../ipsw')]
    path = next((p.resolve() for p in paths if p.is_file()), None)
    if path is None:
        return None
    if path.stat().st_size % 4096 or path.read_bytes()[32:36] != b'NXSB':
        raise SystemExit(f'{path} 不是 APFS 镜像')
    return path


def embed_image():
    path, source, target = app_image(), OUT / 'app-image.S', OUT / 'app-image.o'
    source.write_text('\n'.join(['.section __DATA,__const', '.p2align 14', '.globl _gts7l_app_image_start', '_gts7l_app_image_start:',
                                 *([f'.incbin "{path}"'] if path else []), '.globl _gts7l_app_image_end', '_gts7l_app_image_end:', '.quad 0', '']))
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot', '-c', source, '-o', target], check=True)
    return target


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    recipe = platform_recipe()
    driver, reference = OUT / 'Gts7lUfs.o', OUT / 'IOBlockStorageDevice-reference.o'
    core = [OUT / f'{name}.o' for name in ('UfsCore', 'UfsPort', 'RootPolicy')]
    for target in core:
        compile_core(SOURCE / f'{target.stem}.c', target)
    compile_object(recipe, SOURCE / 'Gts7lUfs.cpp', driver, '-I', str(SOURCE))
    compile_object(recipe, ROOT / 'refer/IOStorageFamily/IOBlockStorageDevice.cpp', reference, '-Wno-deprecated-declarations', '-Wno-error')
    methods = vtable_names(reference.read_bytes(), f'__ZTV{CLASS}')
    own = vtable_names(driver.read_bytes(), '__ZTV12Gts7lUfsDisk')
    if len(own) != len(methods) or '___cxa_pure_virtual' in own:
        raise SystemExit(f'虚函数表不完整：{len(own)} 格，父类 {len(methods)} 格')
    for i, (mine, base) in enumerate(zip(own, methods)):
        # 每一格要么沿用父类，要么是本类对同名函数的重载
        renamed = base.replace(CLASS, '12Gts7lUfsDisk').replace('9IOService', '12Gts7lUfsDisk')
        if mine != base and base != '___cxa_pure_virtual' and mine != renamed and '12Gts7lUfsDisk' not in mine:
            raise SystemExit(f'第 {i} 格不匹配：{mine}，父类为 {base}')

    cache, slide = kernelcache_and_slide()
    found = locate(Family(cache), methods)
    needed = sorted(name for name, kind, _ in object_symbols(driver.read_bytes())[1] if kind == 1 and CLASS in name)
    missing = [name for name in needed if name not in found]
    if missing:
        raise SystemExit('没有找到：' + '、'.join(missing))
    bindings = OUT / 'bindings.S'
    bindings.write_text(''.join(f'.globl {name}\n.set {name}, {found[name] + slide:#x}\n' for name in needed))
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot', '-c', bindings, '-o', OUT / 'bindings.o'], check=True)
    archive = OUT / 'libGts7lUfs.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, driver, *core, embed_image(), OUT / 'bindings.o'], check=True)
    (OUT / 'bindings.json').write_text(json.dumps({name: hex(found[name] + slide) for name in needed}, indent=2) + '\n')
    print(f'{archive}：虚函数表 {len(own)} 格，绑定 {len(needed)} 个 IOStorageFamily 符号')


if __name__ == '__main__':
    main()
