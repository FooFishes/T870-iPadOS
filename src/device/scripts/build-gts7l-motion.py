#!/usr/bin/env python3
"""编译运动传感器的系统接口，并把它的父类 IOHIDEventService 绑定到预链接的 IOHIDFamily。

做法与 build-gts7l-touch.py 相同：公开头文件不在构建目录里，按声明顺序给出需要的虚函数，其余的格只占位置。
地址是预链接之前的，来自 21H461 的内核缓存；下面逐项核对对应的指令，任何一项不符就停止。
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

SOURCE = ROOT / 'kits/gts7lwifi/Gts7lMotion'
OUT = ROOT / 'build/gts7l-motion'
FAMILY = 'com.apple.iokit.IOHIDFamily'
CLASS, OWN = '17IOHIDEventService', '18Gts7lMotionService'

INSTANCE_SIZE = 0xc8
SERVICE_SLOTS, SLOTS = 168, 219
TABLE, CONSTRUCTOR, DESTRUCTOR, REGISTER = 0xfffffff006d05e00, 0xfffffff005aeb014, 0xfffffff005aeb034, 0xfffffff005aeafbc
WITH_BYTES = 0xfffffff005b01c90
# 直接调用或重载的虚函数：格号 -> (声明, 原函数开头的指令)
METHODS = {
    178: ('OSString *getProduct()', 'fd7bbfa9fd030091086040f9000140f9'),
    189: ('IOReturn setSystemProperties(OSDictionary *)', 'f85fbca9f65701a9f44f02a9fd7b03a9'),
    190: ('OSArray *getDeviceUsagePairs()', 'f657bda9f44f01a9fd7b02a9fd830091'),
    191: ('UInt32 getReportInterval()', 'f44fbea9fd7b01a9fd430091889000f0'),
    198: ('void dispatchEvent(IOHIDEvent *, IOOptionBits)', 'ffc301d1f85f03a9f65704a9f44f05a9'),
}

HEADER = '''// 由 scripts/build-gts7l-motion.py 生成。IOHIDEventService 的二进制布局，已对照内核缓存核对
#pragma once
#include <IOKit/IOService.h>

class IOHIDEvent;
class IOHIDEventService : public IOService {{
  OSDeclareAbstractStructors(IOHIDEventService)
  unsigned char hidden[{size:#x} - sizeof(IOService)];
public:
  void free() override;
  bool init(OSDictionary *properties = nullptr) override;
  IOReturn setProperties(OSObject *) override;
  bool start(IOService *) override;
  void stop(IOService *) override;
  void close(IOService *, IOOptionBits = 0) override;
  bool handleOpen(IOService *, IOOptionBits, void *) override;
  void handleClose(IOService *, IOOptionBits) override;
  bool handleIsOpen(const IOService *) const override;
  bool matchPropertyTable(OSDictionary *, SInt32 *) override;
  IOReturn message(UInt32, IOService *, void *) override;
  IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
  IOReturn Dispatch(IORPC) override;
{methods}
}};
static_assert(sizeof(IOHIDEventService) == {size:#x}, "instance size");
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
    """核对各个地址，返回虚函数表的各格和要绑定的符号。"""
    def code(va, count):
        return struct.unpack(f'<{count}I', family.read(va, 4 * count))

    def address(va, first, second):
        """adrp 加 add 得到的地址。"""
        return ufs.page(va, first) + (second >> 10 & 0xfff)
    words = struct.unpack(f'<{SLOTS + 3}Q', family.read(TABLE, 8 * (SLOTS + 3)))
    entries = words[2:-1]
    expect(words[:2] == (0, 0) and words[-1] == 0 and all(entries), '虚函数表的格数')
    expect(family.address['___cxa_pure_virtual'] not in entries, '虚函数表里有纯虚函数')

    c = code(CONSTRUCTOR, 8)
    expect('__ZN9IOServiceC2EPK11OSMetaClass' in family.imported(family.branch(CONSTRUCTOR + 8))
           and address(CONSTRUCTOR + 12, c[3], c[4]) == TABLE + 16 and c[5] == 0xf9000008 and c[7] == 0xd65f03c0, '构造函数')
    expect('__ZN9IOServiceD2Ev' in family.imported(family.branch(DESTRUCTOR)), '析构函数')
    getter = code(entries[7], 3)
    expect(getter[2] == 0xd65f03c0, 'getMetaClass')
    # 登记元类：名称和对象大小
    r = code(REGISTER, 8)
    expect(family.read(address(REGISTER + 8, r[2], r[3]), 18) == b'IOHIDEventService\0' and r[6] == 0x52800003 | INSTANCE_SIZE << 5
           and '__ZN11OSMetaClassC2EPKcPKS_j' in family.imported(family.branch(REGISTER + 28)), '元类和对象大小')
    for slot, (name, prefix) in METHODS.items():
        expect(family.read(entries[slot], len(prefix) // 2).hex() == prefix, f'第 {slot} 格 {name}')

    # IOHIDEvent::withBytes：长度至少 28 字节，读出事件个数和属性长度，类型不超过 40
    b = code(WITH_BYTES, 40)
    expect(b[0] == 0xd10243ff and b[9] == 0xb4000d20 and b[10] == 0xf100703f and 0x7100a35f in b, 'IOHIDEvent::withBytes')
    return entries, {f'__ZTV{CLASS}': TABLE, f'__ZN{CLASS}C2EPK11OSMetaClass': CONSTRUCTOR, f'__ZN{CLASS}D2Ev': DESTRUCTOR,
                     f'__ZN{CLASS}10gMetaClassE': address(entries[7], *getter[:2]), '_gts7l_event_with_bytes': WITH_BYTES}


def write_header():
    methods = [f'  virtual {METHODS[i][0]};' if i in METHODS else
               f'  virtual __attribute__((deprecated("布局占位，不能调用"))) void opaque{i}();' for i in range(SERVICE_SLOTS, SLOTS)]
    (OUT / 'OriginalEventService.h').write_text(HEADER.format(size=INSTANCE_SIZE, methods='\n'.join(methods)))


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    platform, ufs = load('build-gts7l-platform.py'), load('build-gts7l-ufs.py')
    ufs.FAMILY = FAMILY
    cache, slide = ufs.kernelcache_and_slide()
    family = ufs.Family(cache)
    entries, found = original_class(ufs, family)
    write_header()

    core, driver = OUT / 'MotionEvent.o', OUT / 'Gts7lMotion.o'
    ufs.compile_core(SOURCE / 'MotionEvent.c', core)
    ufs.compile_object(platform, SOURCE / 'Gts7lMotion.cpp', driver, '-I', str(OUT))

    # 逐格比较我们编译出的虚函数表与原表
    compiled = ufs.vtable_names(driver.read_bytes(), f'__ZTV{OWN}')
    expect(len(compiled) == SLOTS, f'编译出的虚函数表有 {len(compiled)} 格')
    for i, (name, va) in enumerate(zip(compiled, entries)):
        if OWN in name:
            expect(i < SERVICE_SLOTS or i in METHODS, f'不该重载第 {i} 格 {name}')
        elif CLASS in name:
            found[name] = va
        else:
            expect(i < SERVICE_SLOTS and name in family.names.get(va, []), f'第 {i} 格 {name}')

    needed = sorted(name for name, kind, _ in ufs.object_symbols(driver.read_bytes())[1] if kind == 1 and (CLASS in name or name == '_gts7l_event_with_bytes'))
    missing = [name for name in needed if name not in found]
    expect(not missing, f'没有地址的父类符号 {missing}')
    bindings = OUT / 'bindings.S'
    bindings.write_text(''.join(f'.globl {name}\n.set {name}, {found[name] + slide:#x}\n' for name in needed))
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot', '-c', bindings, '-o', OUT / 'bindings.o'], check=True)
    archive = OUT / 'libGts7lMotion.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, driver, core, OUT / 'bindings.o'], check=True)
    print(f'{archive}：虚函数表 {SLOTS} 格，绑定 {len(needed)} 个 IOHIDFamily 符号')


if __name__ == '__main__':
    main()
