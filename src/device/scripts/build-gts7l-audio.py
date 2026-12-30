#!/usr/bin/env python3
"""编译声音驱动，并把它的父类 IOAudio2Device 绑定到预链接的 IOAudio2Family。

IOAudio2Family 没有公开的头文件。虚函数的顺序和参数取自上游 NativeIOA2Audio 的 OriginalIOAudio2ABI.h（iOS 27），
在 21H461 的内核缓存里逐项核对过。下面的地址都是预链接之前的，任何一项不符就停止：
  - 虚函数表共 197 格，前 168 格来自 IOService，没有纯虚函数；
  - 构造函数调用 IOService 的构造函数，再写入这张虚函数表；
  - 登记元类时的对象大小是 0xe8；
  - 重载或直接调用的虚函数，开头的指令与核对时相同。
"""
import importlib.util
import os
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
UNIXNU = ROOT.parents[4]
HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(ROOT / 'scripts'), str(ROOT / 'kits/XnuPrelink')]
from kernel_target import TRIPLE  # noqa: E402

SOURCE = ROOT / 'kits/gts7lwifi/Gts7lAudio'
OUT = ROOT / 'build/gts7l-audio'
FAMILY = 'com.apple.iokit.IOAudio2Family'
CLASS, OWN = '14IOAudio2Device', '16Gts7lAudioDevice'

TABLE, CONSTRUCTOR, DESTRUCTOR = 0xfffffff006dfc458, 0xfffffff005f7c88c, 0xfffffff005f7c8cc
INSTANCE_SIZE = 0xe8
SERVICE_SLOTS, SLOTS = 168, 197
# 格号 -> 声明
METHODS = {
    168: 'bool isIOEngineRunning() const',
    169: 'IOReturn startIOEngine()',
    170: 'IOReturn stopIOEngine()',
    174: 'IOAudio2EngineStatus *getIOEngineStatus() const',
    183: 'IOReturn setControlValue(uint32_t control, uint32_t value, uint32_t *result)',
    190: 'IOReturn setStreamActive(uint32_t stream, uint32_t active)',
    193: 'IOReturn getIOBufferForStream(uint32_t stream, IOOptionBits *options, IOMemoryDescriptor **memory)',
}

HEADER = '''// 由 scripts/build-gts7l-audio.py 生成。IOAudio2Device 的二进制布局，已对照内核缓存核对
#pragma once
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>

// 与系统的声音服务共享的引擎状态
struct IOAudio2EngineStatus {{ uint64_t sampleTime, hostTime, seed, clientInput, clientOutput; }};

class IOAudio2Device : public IOService {{
  OSDeclareDefaultStructors(IOAudio2Device)
  unsigned char hidden[{size:#x} - sizeof(IOService)];
public:
  void free() override;
  bool init(OSDictionary *properties = nullptr) override;
  IOReturn setProperties(OSObject *) override;
  IOReturn configureReport(IOReportChannelList *, IOReportConfigureAction, void *, void *) override;
  IOReturn updateReport(IOReportChannelList *, IOReportUpdateAction, void *, void *) override;
  bool start(IOService *) override;
  void stop(IOService *) override;
  IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
{methods}
}};
static_assert(sizeof(IOAudio2Device) == {size:#x}, "instance size");
'''


def load(name):
    """设备层的脚本在构建目录和仓库里都可能存在。"""
    path = next(p for p in (HERE / name, Path(os.environ.get('UNIXNU_DEVICE', '')) / 'scripts' / name) if p.is_file())
    spec = importlib.util.spec_from_file_location(path.stem.replace('-', '_'), path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def expect(condition, what):
    if not condition:
        raise SystemExit(f'与内核缓存不符：{what}')


def fourcc(text):
    """clang 把四字符常数放进 w1 的两条指令"""
    value = int.from_bytes(text.encode(), 'big')
    return struct.pack('<2I', 0x52800001 | (value & 0xffff) << 5, 0x72a00001 | (value >> 16) << 5)


def original_class(ufs, family):
    """返回虚函数表的各格，以及构造函数等符号的地址。"""
    words = struct.unpack(f'<{SLOTS + 3}Q', family.read(TABLE, 8 * (SLOTS + 3)))
    entries = words[2:-1]
    service = struct.unpack(f'<{SERVICE_SLOTS}Q', family.read(family.address['__ZTV9IOService'] + 16, 8 * SERVICE_SLOTS))
    expect(words[0] == words[1] == words[-1] == 0 and all(entries) and family.address['___cxa_pure_virtual'] not in entries, '虚函数表的格数')
    expect(sum(a == b for a, b in zip(entries, service)) == SERVICE_SLOTS - 11, '重载的 IOService 虚函数')

    calls = lambda va, name: any(name in family.imported(family.branch(va + 4 * i)) for i in range(5))   # noqa: E731
    expect(calls(CONSTRUCTOR, '__ZN9IOServiceC2EPK11OSMetaClass'), '构造函数')
    expect(any(ufs.page(CONSTRUCTOR + 4 * i, a) + (b >> 10 & 0xfff) == TABLE + 16
               for i, (a, b) in enumerate(zip(*[struct.unpack('<9I', family.read(CONSTRUCTOR, 36))[k:] for k in (0, 1)]))
               if a & 0x9f000000 == 0x90000000 and b & 0xffc00000 == 0x91000000), '构造函数写入的虚函数表')
    expect(calls(DESTRUCTOR, '__ZN9IOServiceD2Ev'), '析构函数')

    getter = entries[7]
    a, add, ret = struct.unpack('<3I', family.read(getter, 12))
    expect(a & 0x9f00001f == 0x90000000 and add & 0xffc003ff == 0x91000000 and ret == 0xd65f03c0, 'getMetaClass')
    meta = ufs.page(getter, a) + (add >> 10 & 0xfff)
    base, code = family.words('__TEXT_EXEC')
    sizes = set()
    for i in range(12, len(code) - 12):
        if code[i] & 0x9f00001f == 0x90000000 and code[i + 1] & 0xffc003ff == 0x91000000 and \
                ufs.page(base + 4 * i, code[i]) + (code[i + 1] >> 10 & 0xfff) == meta:
            is_call = [w & 0x7c000000 == 0x14000000 or w == 0xd65f03c0 for w in code[i - 12:i + 12]]
            first = i - 12 + max((k + 1 for k in range(12) if is_call[k]), default=0)
            last = i - 12 + min((k for k in range(12, 24) if is_call[k]), default=12)
            sizes |= {w >> 5 & 0xffff for w in code[first:last] if w & 0xffe0001f == 0x52800003}
    expect(sizes == {INSTANCE_SIZE}, f'对象大小 {[hex(s) for s in sizes]}')

    # 用各函数里能认出的内容确认格号：运行标志在 0x8c，开始和停止时分别发出 goin、halt 通知
    expect(family.read(entries[168], 8).hex() == '00304239c0035fd6', 'isIOEngineRunning')
    expect(fourcc('goin') in family.read(entries[169], 0xe0), 'startIOEngine')
    expect(fourcc('halt') in family.read(entries[170], 0xe0), 'stopIOEngine')
    # 原来的实现只把第二个参数写进第三个参数，再返回“不支持”
    expect(family.read(entries[183], 8).hex() == '430000b4620000b9', 'setControlValue')
    return entries, {f'__ZTV{CLASS}': TABLE, f'__ZN{CLASS}C2EPK11OSMetaClass': CONSTRUCTOR, f'__ZN{CLASS}D2Ev': DESTRUCTOR,
                     f'__ZN{CLASS}10gMetaClassE': meta}


def write_header():
    methods = [f'  virtual {METHODS[i]};' if i in METHODS else
               f'  virtual __attribute__((deprecated("布局占位，不能调用"))) void opaque{i}();' for i in range(SERVICE_SLOTS, SLOTS)]
    (OUT / 'OriginalAudioDevice.h').write_text(HEADER.format(size=INSTANCE_SIZE, methods='\n'.join(methods)))


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    platform, ufs = load('build-gts7l-platform.py'), load('build-gts7l-ufs.py')
    ufs.FAMILY = FAMILY
    cache, slide = ufs.kernelcache_and_slide()
    family = ufs.Family(cache)
    entries, found = original_class(ufs, family)
    write_header()

    core = [OUT / f'{name}.o' for name in ('AudioRing', 'MicLink', 'TxMacro')]
    for target in core:
        ufs.compile_core(SOURCE / f'{target.stem}.c', target)
    driver, microphone = OUT / 'Gts7lAudio.o', OUT / 'Microphone.o'
    ufs.compile_object(platform, SOURCE / 'Gts7lAudio.cpp', driver, '-I', str(OUT))
    ufs.compile_object(platform, SOURCE / 'Microphone.cpp', microphone, '-I', str(UNIXNU / 'kits/ArmSmmu4K'))

    # 逐格比较我们编译出的虚函数表与原表
    compiled = ufs.vtable_names(driver.read_bytes(), f'__ZTV{OWN}')
    expect(len(compiled) == SLOTS, f'编译出的虚函数表有 {len(compiled)} 格')
    for i, (name, va) in enumerate(zip(compiled, entries)):
        if OWN in name:
            expect(i < SERVICE_SLOTS or i in METHODS, f'不该重载第 {i} 格 {name}')
        elif CLASS in name:
            expect(va not in family.names, f'第 {i} 格 {name} 在原表里属于内核')
            found[name] = va
        else:
            expect(i < SERVICE_SLOTS and name in family.names.get(va, []), f'第 {i} 格 {name}')
    # 被我们重载的格不出现在上面，父类的实现另外按格号绑定
    for name, slot in (('4freeEv', 14), ('13startIOEngineEv', 169), ('12stopIOEngineEv', 170)):
        found[f'__ZN{CLASS}{name}'] = entries[slot]

    needed = sorted(name for name, kind, _ in ufs.object_symbols(driver.read_bytes())[1] if kind == 1 and CLASS in name)
    missing = [name for name in needed if name not in found]
    expect(not missing, f'没有地址的父类符号 {missing}')
    bindings = OUT / 'bindings.S'
    bindings.write_text(''.join(f'.globl {name}\n.set {name}, {found[name] + slide:#x}\n' for name in needed))
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot', '-c', bindings, '-o', OUT / 'bindings.o'], check=True)
    archive = OUT / 'libGts7lAudio.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, driver, microphone, *core, OUT / 'bindings.o'], check=True)
    print(f'{archive}：虚函数表 {SLOTS} 格，绑定 {len(needed)} 个 IOAudio2Family 符号')


if __name__ == '__main__':
    main()
