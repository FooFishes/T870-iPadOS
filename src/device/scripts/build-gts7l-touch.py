#!/usr/bin/env python3
"""编译触摸屏驱动，并把它的父类 IOHIDDevice 绑定到预链接的 IOHIDFamily。

IOHIDFamily 的公开头文件不在构建目录里，所以这里按它的声明顺序给出需要的虚函数，其余的格只占位置。
地址从内核缓存里读出，逐项核对，任何一项不符就停止：
  - 虚函数表共 207 格，前 168 格来自 IOService，唯一的纯虚函数是第 180 格 newReportDescriptor；
  - 构造函数调用 IOService 的构造函数，再写入这张虚函数表；
  - 元类登记的对象大小是 0xd0。
边缘手势的标记还用到 IOHIDEventDriver 和 IOHIDEvent 的几个虚函数，同样核对它们的指令。
"""
import importlib.util
import os
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(ROOT / 'scripts'), str(ROOT / 'kits/XnuPrelink')]
from kernel_target import TRIPLE  # noqa: E402

SOURCE = ROOT / 'kits/gts7lwifi/Gts7lTouch'
OUT = ROOT / 'build/gts7l-touch'
FAMILY = 'com.apple.iokit.IOHIDFamily'
CLASS, OWN = '11IOHIDDevice', '13Gts7lHidPanel'

INSTANCE_SIZE = 0xd0
SERVICE_SLOTS, SLOTS, PURE = 168, 207, 180
# 直接调用或重载的虚函数：格号 -> 声明
METHODS = {
    171: 'OSString *newTransportString() const',
    173: 'OSString *newProductString() const',
    174: 'OSNumber *newVendorIDNumber() const',
    175: 'OSNumber *newProductIDNumber() const',
    180: 'IOReturn newReportDescriptor(IOMemoryDescriptor **) const',
    181: 'IOReturn handleReport(IOMemoryDescriptor *, unsigned type, IOOptionBits)',
}

# 驱动按格号使用的虚函数：说明 -> (虚函数表, 格数, 格号, 开头的指令)。地址是预链接之前的
DRIVER_TABLE, EVENT_TABLE = 0xfffffff006d06a68, 0xfffffff006d07318
USED = {
    'IOHIDEventDriver::dispatchEvent': (DRIVER_TABLE, 220, 198, 'f85fbca9f65701a9f44f02a9fd7b03a9fdc30091f30302aaf40301aa'),
    'IOHIDEvent::getType': (EVENT_TABLE, 37, 18, '080840f9000540b9c0035fd6'),
    'IOHIDEvent::getIntegerValue': (EVENT_TABLE, 37, 23, 'f44fbea9fd7b01a9fd430091f30301aae80300aa347c1053600000b4'),
    'IOHIDEvent::setIntegerValue': (EVENT_TABLE, 37, 24, 'f657bda9f44f01a9fd7b02a9fd830091f30302aaf40301aa357c1053'),
}

HEADER = '''// 由 scripts/build-gts7l-touch.py 生成。IOHIDDevice 的二进制布局，已对照内核缓存核对
#pragma once
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>

class IOHIDDevice : public IOService {{
  OSDeclareAbstractStructors(IOHIDDevice)
  unsigned char hidden[{size:#x} - sizeof(IOService)];
public:
  using IOService::setProperty;
  void free() override;
  bool init(OSDictionary *properties = nullptr) override;
  bool setProperty(const OSSymbol *, OSObject *) override;
  bool willTerminate(IOService *, IOOptionBits) override;
  IOReturn configureReport(IOReportChannelList *, IOReportConfigureAction, void *, void *) override;
  IOReturn updateReport(IOReportChannelList *, IOReportUpdateAction, void *, void *) override;
  bool start(IOService *) override;
  void stop(IOService *) override;
  bool handleOpen(IOService *, IOOptionBits, void *) override;
  void handleClose(IOService *, IOOptionBits) override;
  bool handleIsOpen(const IOService *) const override;
  bool matchPropertyTable(OSDictionary *, SInt32 *) override;
  IOReturn message(UInt32, IOService *, void *) override;
  IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
  IOReturn Dispatch(IORPC) override;
{methods}
}};
static_assert(sizeof(IOHIDDevice) == {size:#x}, "instance size");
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


def original_class(ufs, family):
    """返回虚函数表的 207 个地址，以及构造函数等符号的地址（都是预链接之前的）。"""
    service = struct.unpack(f'<{SERVICE_SLOTS}Q', family.read(family.address['__ZTV9IOService'] + 16, 8 * SERVICE_SLOTS))
    pure = family.address['___cxa_pure_virtual']
    start, size = family.segments['__DATA_CONST']
    words = struct.unpack(f'<{size // 8}Q', family.read(start, size & ~7))

    def is_table(i):
        entries = words[i:i + SLOTS]
        return (words[i - 1] == words[i - 2] == words[i + SLOTS] == 0 and all(entries)
                and [k for k, va in enumerate(entries) if va == pure] == [PURE]
                and sum(a == b for a, b in zip(entries, service)) > SERVICE_SLOTS - 30)
    at = ufs.only((i for i in range(2, len(words) - SLOTS) if is_table(i)), f'{CLASS} 虚函数表')
    table, entries = start + 8 * at - 16, words[at:at + SLOTS]

    # 构造函数：保存现场、调用 IOService 的构造函数、写入虚函数表地址
    base, code = family.words('__TEXT_EXEC')
    constructors = []
    for i in range(3, len(code) - 3):
        if code[i] & 0x9f00001f == 0x90000008 and code[i + 1] & 0xffc003ff == 0x91000108:
            va = base + 4 * i
            if ufs.page(va, code[i]) + (code[i + 1] >> 10 & 0xfff) == table + 16 and \
                    '__ZN9IOServiceC2EPK11OSMetaClass' in family.imported(family.branch(va - 4)):
                constructors.append(va - 12)
    constructor = ufs.only(constructors, '构造函数')
    destructor = constructor + 0x20
    expect('__ZN9IOServiceD2Ev' in family.imported(family.branch(destructor)), '析构函数')

    getter = entries[7]
    a, add, ret = struct.unpack('<3I', family.read(getter, 12))
    expect(a & 0x9f00001f == 0x90000000 and add & 0xffc003ff == 0x91000000 and ret == 0xd65f03c0, 'getMetaClass')
    meta = ufs.page(getter, a) + (add >> 10 & 0xfff)
    sizes = set()
    for i in range(12, len(code) - 12):
        if code[i] & 0x9f00001f == 0x90000000 and code[i + 1] & 0xffc003ff == 0x91000000 and \
                ufs.page(base + 4 * i, code[i]) + (code[i + 1] >> 10 & 0xfff) == meta:
            is_call = [w & 0x7c000000 == 0x14000000 or w == 0xd65f03c0 for w in code[i - 12:i + 12]]
            first = i - 12 + max((k + 1 for k in range(12) if is_call[k]), default=0)
            last = i - 12 + min((k for k in range(12, 24) if is_call[k]), default=12)
            sizes |= {w >> 5 & 0xffff for w in code[first:last] if w & 0xffe0001f == 0x52800003}
    expect(sizes == {INSTANCE_SIZE}, f'对象大小 {[hex(s) for s in sizes]}')
    return entries, {f'__ZTV{CLASS}': table, f'__ZN{CLASS}C2EPK11OSMetaClass': constructor, f'__ZN{CLASS}D2Ev': destructor,
                     f'__ZN{CLASS}10gMetaClassE': meta}


def check_used(family):
    for name, (table, slots, slot, code) in USED.items():
        entries = struct.unpack(f'<{slots + 3}Q', family.read(table - 16, 8 * (slots + 3)))
        expect(entries[:2] == (0, 0) and entries[-1] == 0 and all(entries[2:-1]), f'{name} 所在的虚函数表')
        expect(family.read(entries[2 + slot], len(code) // 2).hex() == code, name)


def write_header():
    methods = [f'  virtual {METHODS[i]}{" = 0" if i == PURE else ""};' if i in METHODS else
               f'  virtual __attribute__((deprecated("布局占位，不能调用"))) void opaque{i}();' for i in range(SERVICE_SLOTS, SLOTS)]
    (OUT / 'OriginalHidDevice.h').write_text(HEADER.format(size=INSTANCE_SIZE, methods='\n'.join(methods)))


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    platform, ufs = load('build-gts7l-platform.py'), load('build-gts7l-ufs.py')
    ufs.FAMILY = FAMILY
    cache, slide = ufs.kernelcache_and_slide()
    family = ufs.Family(cache)
    entries, found = original_class(ufs, family)
    check_used(family)
    found['_gts7l_event_driver_vtable'] = DRIVER_TABLE
    write_header()

    core = [OUT / f'{name}.o' for name in ('Nt36523', 'TouchReport')]
    for target in core:
        ufs.compile_core(SOURCE / f'{target.stem}.c', target)
    driver, bus = OUT / 'Gts7lTouch.o', OUT / 'I2cBus.o'
    for target in (driver, bus):
        ufs.compile_object(platform, SOURCE / f'{target.stem}.cpp', target, '-I', str(OUT))

    # 逐格比较我们编译出的虚函数表与原表
    compiled = ufs.vtable_names(driver.read_bytes(), f'__ZTV{OWN}')
    expect(len(compiled) == SLOTS, f'编译出的虚函数表有 {len(compiled)} 格')
    for i, (name, va) in enumerate(zip(compiled, entries)):
        if OWN in name:
            expect(i < SERVICE_SLOTS or i in METHODS, f'不该重载第 {i} 格 {name}')
        elif CLASS in name:
            expect(i != PURE, f'第 {i} 格没有实现')
            found[name] = va
        else:
            expect(i < SERVICE_SLOTS and name in family.names.get(va, []), f'第 {i} 格 {name}')

    needed = sorted(name for name, kind, _ in ufs.object_symbols(driver.read_bytes())[1] if kind == 1 and (CLASS in name or name == '_gts7l_event_driver_vtable'))
    missing = [name for name in needed if name not in found]
    expect(not missing, f'没有地址的父类符号 {missing}')
    bindings = OUT / 'bindings.S'
    bindings.write_text(''.join(f'.globl {name}\n.set {name}, {found[name] + slide:#x}\n' for name in needed))
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot', '-c', bindings, '-o', OUT / 'bindings.o'], check=True)
    archive = OUT / 'libGts7lTouch.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, driver, bus, *core, OUT / 'bindings.o'], check=True)
    print(f'{archive}：虚函数表 {SLOTS} 格，绑定 {len(needed)} 个 IOHIDFamily 符号')


if __name__ == '__main__':
    main()
