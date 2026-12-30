#!/usr/bin/env python3
"""编译显示驱动，生成内核强制链接的静态库。

显示用上游组件 GopFramebuffer：它继承系统自带的 IOMobileFramebufferLegacy，把合成器交来的画面复制到
引导程序点亮的帧缓冲。本机的部分在 package/Gts7lDisplay。

IOMobileFramebufferLegacy 没有公开的头文件和符号。这里给出它的类布局和需要的地址，逐项对照内核缓存里的
指令和虚函数表，任何一项不符就停止。地址是预链接之后的（内核缓存里的地址加 slide）。
"""
import hashlib
import importlib.util
import json
import os
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(ROOT / 'scripts'), str(ROOT / 'kits/XnuPrelink')]
from kernel_target import TRIPLE, check_object  # noqa: E402

OUT = ROOT / 'build/native-legacy-display'      # 内核编译脚本固定从这里取
PACKAGE = ROOT / 'kits/gts7lwifi/Gts7lDisplay'
UNIXNU = ROOT.parents[4]
CLASS = '25IOMobileFramebufferLegacy'
OWN = '19NativeLegacyDisplay'
FAMILY = 'com.apple.iokit.IOMobileGraphicsFamily'

INSTANCE_SIZE = 0x18a0
SERVICE_SLOTS, SLOTS = 168, 358                 # IOService 的虚函数数，以及全部虚函数数
CONSTRUCTOR, DESTRUCTOR = 0xfffffff0057865cc, 0xfffffff005786618
META_CLASS = 0xfffffff006b35940
PURE = (211, 213, 245, 246, 306, 307, 337, 338, 345)

# 组件直接调用或重载的虚函数：格号 -> 声明。其余的格只占位置，不允许从源码调用
METHODS = {
    184: 'bool isMainDisplay()',
    188: 'IOReturn getDotPitch(uint32_t *)',
    213: 'IOReturn supportedFrameInfo(uint32_t, uint32_t *, char *, uint32_t *)',
    249: 'void getDisplayDimensions(uint32_t *, uint32_t *)',
    288: 'bool startHardware()',
    290: 'void kickSwapQueue()',
    295: 'void completeCurrentSwap()',
    296: 'bool validateSwap(const OriginalLegacySwapRequest *)',
    301: 'bool getRefreshAttributes(uint64_t *, bool)',
    337: 'IOReturn collectCompletionReports(uint32_t, void *, uint32_t *, uint32_t)',
    345: 'bool cancelSwapsAfterTimeout()',    # 等一帧超过 5 秒、放弃它时调用
    354: 'int applyStateRequest(OriginalLegacyStateRequest *, bool)',
}

# 对象里的字段。交换请求排成双向链表：next 指向下一个请求，previous 指向前一个请求的 next
FIELDS = dict(current=5472, head=5480, tail=5488, vsync=5592, width=5808, height=5812, requested=5836, powered=5840)
REQUEST = dict(rect0=17, rect1=81, masks=792, options=804, dims=816, surfaces=2624, next=2960, previous=2968)

HEADER = '''// 由 scripts/build-gts7l-display.py 生成。IOMobileFramebufferLegacy 的二进制布局，已对照内核缓存核对
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>

enum : unsigned {{
  kRequestRect0 = {rect0}, kRequestRect1 = {rect1}, kRequestMasks = {masks}, kRequestOptions = {options},
  kRequestDims = {dims}, kRequestSurfaces = {surfaces},
  kLegacyVsyncClients = {vsync}, kLegacyStateRequested = {requested}, kLegacyStatePowered = {powered},
}};

struct OriginalLegacySwapRequest {{ unsigned char bytes[{previous} + 8]; }};

// 前两对各是“是否跳过”和“新值”；changed 是第 16 字节。原函数只读前 17 字节
struct OriginalLegacyStateRequest {{ uint32_t skipRequested, requested, skipPowered, powered; uint8_t changed, pad[11]; }};

#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}

class IOMobileFramebufferLegacy : public IOService {{
  OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
  unsigned char hidden[{size:#x} - sizeof(IOService)];

  unsigned char *at(size_t offset) {{ return reinterpret_cast<unsigned char *>(this) + offset; }}
  template <typename T> static T load(const void *from) {{ T value; memcpy(&value, from, sizeof(value)); return value; }}
  template <typename T> static void store(void *to, T value) {{ memcpy(to, &value, sizeof(value)); }}

public:
  void installBootDimensions(uint32_t width, uint32_t height) {{ store(at({width}), width); store(at({height}), height); }}

  const OriginalLegacySwapRequest *pendingSwapRequest() const {{
    return load<const OriginalLegacySwapRequest *>(reinterpret_cast<const unsigned char *>(this) + {head});
  }}

  static const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) {{
    return load<const OriginalLegacySwapRequest *>(request->bytes + {next});
  }}

  // 把队首的请求变成“当前”请求，后面的请求前移一位。原队列持有的引用随之转移
  bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
    if (request == nullptr || load<void *>(at({current})) != nullptr || pendingSwapRequest() != request) return false;
    auto entry = const_cast<unsigned char *>(request->bytes);
    if (load<void *>(entry + {previous}) != at({head})) return false;
    auto following = load<unsigned char *>(entry + {next});
    if (following != nullptr) {{
      store<void *>(following + {previous}, at({head}));
    }} else {{
      if (load<void *>(at({tail})) != entry + {next}) return false;
      store<void *>(at({tail}), at({head}));
    }}
    store<void *>(at({head}), following);
    store<const void *>(at({current}), request);
    return true;
  }}

  void free() override;
  bool init(OSDictionary *properties = nullptr) override;
  IOReturn setProperties(OSObject *) override;
  void systemWillShutdown(IOOptionBits) override;
  IOService *probe(IOService *, SInt32 *) override;
  bool start(IOService *) override;
  void stop(IOService *) override;
  IOWorkLoop *getWorkLoop() const override;
  IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) override;
  IOReturn setPowerState(unsigned long, IOService *) override;
{methods}
}};
static_assert(sizeof(IOMobileFramebufferLegacy) == {size:#x}, "instance size");
'''

# 组件按名称调用的苹果函数：名称 -> (地址, 该处应有的指令)
RET = 0xd65f03c0


def getter(offset, wide):
    """ldr x0/w0, [x0, #offset]; ret"""
    return struct.pack('<2I', (0xf9400000 if wide else 0xb9400000) | (offset // (8 if wide else 4)) << 10, RET)


FUNCTIONS = {
    # IOSurface 的取值函数
    '_native_legacy_surface_descriptor': (0xfffffff004b9ead0, getter(48, True)),
    '_native_legacy_surface_width': (0xfffffff004b9ebbc, getter(88, True)),
    '_native_legacy_surface_height': (0xfffffff004b9ebc4, getter(96, True)),
    '_native_legacy_surface_stride': (0xfffffff004b9ebd4, getter(104, True)),
    '_native_legacy_surface_allocation': (0xfffffff004b9ebfc, getter(144, True)),
    '_native_legacy_surface_format': (0xfffffff004b9ebac, getter(128, False)),
    '_native_legacy_surface_planes': (0xfffffff004b9ebf4, getter(152, False)),
    # 向所有订阅者发送垂直同步消息
    '_native_legacy_vsync_notify': (0xfffffff005796720, bytes.fromhex('ff0302d1fd7b07a9fdc30191a0831ff8')),
    # 发布 IOMFBDisplayRefresh 属性
    '_native_legacy_set_refresh_properties': (0xfffffff00579ebb8, bytes.fromhex('ff0302d1fd7b07a9fdc30191a0031ff8')),
}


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


class Original:
    """内核缓存，地址按预链接之后的写法。"""

    def __init__(self, ufs):
        ufs.FAMILY = FAMILY
        cache, self.slide = ufs.kernelcache_and_slide()
        self.family = ufs.Family(cache)
        self.ufs = ufs

    def read(self, va, length):
        return self.family.read(va - self.slide, length)

    def word(self, va):
        return struct.unpack('<I', self.read(va, 4))[0]

    def call(self, va):
        """bl 的目标"""
        target = self.family.branch(va - self.slide)
        return target and target + self.slide

    def address(self, va):
        """adrp x8 / add x8, x8, # 得到的地址"""
        a, b = struct.unpack('<2I', self.read(va, 8))
        expect(a & 0x9f00001f == 0x90000008 and b & 0xffc003ff == 0x91000108, f'{va:#x} 处取地址的指令')
        return self.ufs.page(va, a) + (b >> 10 & 0xfff)


def original_vtable(cache):
    """核对构造函数的调用链，取出虚函数表。返回表地址和 358 个（预链接前的）函数地址。"""
    table = cache.address(CONSTRUCTOR + 0xc)
    service = cache.call(CONSTRUCTOR + 0x30)
    expect(service and cache.call(DESTRUCTOR + 0x18), '构造和析构函数调用父类')
    raw = cache.read(table, 16 + 8 * SLOTS + 24)
    entries = struct.unpack_from(f'<{SLOTS}Q', raw, 16)
    expect(raw[:16] == bytes(16) and all(entries) and raw[-24:] == bytes(24), '虚函数表的范围')
    names = cache.family.names
    pure = tuple(i for i, va in enumerate(entries) if '___cxa_pure_virtual' in names.get(va, []))
    expect(pure == PURE, f'纯虚函数的位置 {pure}')
    # 宽和高的字段位置，取自 getDisplayDimensions
    size = entries[249] + cache.slide
    for offset, field in ((0x30, 'width'), (0x58, 'height')):
        expect(cache.word(size + offset) == 0xb9400108 | FIELDS[field] // 4 << 10, f'{field} 的位置')
    return table, entries


def write_header():
    methods = []
    for i in range(SERVICE_SLOTS, SLOTS):
        tail = ' = 0;' if i in PURE else ';'
        methods.append(f'  virtual {METHODS[i]}{tail}' if i in METHODS else
                       f'  virtual __attribute__((noreturn)) void opaque{i}(){tail}' if i in PURE else
                       f'  virtual __attribute__((deprecated("布局占位，不能调用"))) void opaque{i}();')
    leaves = ' '.join(f'LEAF({i})' for i in PURE if i not in METHODS)
    (OUT / 'OriginalLegacyFramebufferABI.h').write_text(
        HEADER.format(leaves=leaves, size=INSTANCE_SIZE, methods='\n'.join(methods), **FIELDS, **REQUEST))


def bind_vtable(ufs, driver, cache, entries):
    """逐格比较我们编译出的虚函数表与原表，返回需要绑定的父类函数。"""
    compiled = ufs.vtable_names(driver, f'__ZTV{OWN}')
    expect(len(compiled) == SLOTS, f'编译出的虚函数表有 {len(compiled)} 格')
    found = {}
    for i, (name, va) in enumerate(zip(compiled, entries)):
        if OWN in name:
            expect(i < SERVICE_SLOTS or i in METHODS or i in PURE, f'不该重载第 {i} 格 {name}')
        elif CLASS in name:
            expect(i not in PURE, f'第 {i} 格没有实现')
            found[name] = va + cache.slide
        else:
            expect(i < SERVICE_SLOTS and name in cache.family.names.get(va, []), f'第 {i} 格 {name}')
    return found


def redirect_calls(ufs, path, absent, guard):
    """组件用“地址是否为空”判断可选功能是否存在，然后才调用。空地址不能作为 bl 的目标，所以把这些调用
    改指向 guard；判断本身仍然得到空地址，正常情况下走不到 guard。"""
    data = bytearray(path.read_bytes())
    image, symbols = ufs.object_symbols(bytes(data))
    index = {name: i for i, (name, _, _) in enumerate(symbols)}
    changed = 0
    for section in (s for segment in image['segments'] for s in segment['sections']):
        offset, count = struct.unpack_from('<II', data, section['command_offset'] + 56)
        for at in range(offset, offset + 8 * count, 8):
            word, = struct.unpack_from('<I', data, at + 4)
            if word >> 28 == 2 and word >> 27 & 1 and symbols[word & 0xffffff][0] in absent:
                struct.pack_into('<I', data, at + 4, word & 0xff000000 | index[guard])
                changed += 1
    path.write_bytes(data)
    return changed


# 编译时对组件的副本做的修改：原文、改成什么、说明
CHANGES = (
    # 组件按 DPU 9.2 的位置提交换画面、查询是否生效（CTL 0 在 0x15000）。本机是 DPU 6.0，CTL 0 在 0x1000，按原来的地址读会引起总线错误
    (',kCtlFlush=0x15018,', ',kCtlFlush=0x1018,', ' CTL 寄存器的位置'),
    # 映射窗口时把画面的内存对象也交给驱动。只有页的地址，驱动没有办法在组件释放以后继续固定住它，见 DisplayMemory.cpp 的 frames
    ('native_ufs_dpu_map(unsigned slot,const uint64_t *pages,unsigned count)',
     'native_ufs_dpu_map(unsigned slot,const uint64_t *pages,unsigned count,IOMemoryDescriptor *memory)', '映射窗口的函数'),
    ('native_ufs_dpu_map(unsigned(pick),directPages,count)', 'native_ufs_dpu_map(unsigned(pick),directPages,count,mapMem)', '映射窗口的地方'),
)


def completes_in_call(text):
    """组件收下 GPU 复制完的一帧时，是不是先通知结果再返回，而且就在这次调用里。Scanout.cpp 的 finishSwap 靠这个顺序判断有没有收下。
    只比较去掉空白以后的原文：组件改了这几句，就要重新看一遍它的顺序。"""
    start = text.find('IOReturn NativeGOPPresenter::completeSwap(')
    body = ''.join(text[start:text.find('\n}', start) + 2].split())
    return (start >= 0 and body.endswith('native_legacy_gpu_complete(done.display,status);returnkIOReturnSuccess;}')
            and body.count('returnkIOReturnSuccess;') == 1 and ''.join(text.split()).count('returnp->completeSwap(q.sequence,(int)q.status);') == 1)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    platform, ufs = load('build-gts7l-platform.py'), load('build-gts7l-ufs.py')
    cache = Original(ufs)
    table, entries = original_vtable(cache)
    write_header()

    def compile_object(source):
        target = OUT / f'{source.stem}.o'
        command, directory = platform.compile_command(source, target)
        # 把画面交给插件的两个函数由 Scanout.cpp 包一层，组件里的改名。GPU 复制的结果也先经过那里：组件收下以后才换画面
        renamed = [f'-Dnative_gop_handoff_{name}=component_gop_handoff_{name}' for name in ('call', 'memory')] if source == presenter else []
        renamed += ['-Dnative_legacy_gpu_complete=gts7l_gpu_copy_complete'] if source == presenter else []
        subprocess.run([*command, *renamed, '-mgeneral-regs-only', '-Wno-unused-parameter', '-DNATIVE_LEGACY_CANCEL_SWAPS=1', '-I', str(OUT),
                        '-I', str(original.parent), '-I', str(UNIXNU / 'kits/ArmSmmu4K')], cwd=directory, check=True)
        check_object(target.read_bytes(), target.name)
        return target

    original = ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp'
    presenter = original.with_name('NativeGOPPresenter.cpp')
    text = original.read_text(encoding='utf-8')
    for old, new, what in CHANGES:
        expect(text.count(old) == 1, f'显示组件里{what}')
        text = text.replace(old, new)
    expect(completes_in_call(presenter.read_text(encoding='utf-8')), 'NativeGOPPresenter.cpp 通知 GPU 复制结果的顺序，见 Scanout.cpp 的 finishSwap')
    component = OUT / original.name
    component.write_text(text, encoding='utf-8')
    objects = [compile_object(path) for path in (component, presenter, PACKAGE / 'Gts7lDisplay.cpp', PACKAGE / 'Backlight.cpp',
                                                 PACKAGE / 'Scanout.cpp', PACKAGE / 'DisplayMemory.cpp', PACKAGE / 'ColorMatch.cpp',
                                                 PACKAGE / 'Screenshot.cpp')]
    link = OUT / 'PanelLink.o'
    ufs.compile_core(PACKAGE / 'PanelLink.c', link)
    objects.append(link)

    bindings = bind_vtable(ufs, objects[0].read_bytes(), cache, entries)
    bindings |= {f'__ZN{CLASS}C2EPK11OSMetaClass': CONSTRUCTOR, f'__ZN{CLASS}D2Ev': DESTRUCTOR,
                 f'__ZN{CLASS}10gMetaClassE': META_CLASS, f'__ZTV{CLASS}': table}
    for name, (va, code) in FUNCTIONS.items():
        expect(cache.read(va, len(code)) == code, name)
        bindings[name] = va

    tables = [ufs.object_symbols(path.read_bytes())[1] for path in objects]
    defined = {name for table in tables for name, kind, _ in table if kind & 0xe == 0xe}
    undefined = {name for table in tables for name, kind, _ in table if kind & 0xe == 0} - defined
    missing = {name for name in undefined if CLASS in name} - bindings.keys()
    expect(not missing, f'没有地址的父类符号 {sorted(missing)}')

    # 其余没有定义的符号，或者来自内核，或者是组件的可选功能（以 weak_import 声明）
    weak = set()
    for path in objects:
        data = path.read_bytes()
        image = ufs.np.macho(data)
        at = next(offset for command, offset, _ in image['commands'] if command == 2)
        symbols, count, strings, _ = struct.unpack_from('<4I', data, at + 8)
        for i in range(count):
            name, kind, _, description, _ = struct.unpack_from('<IBBHQ', data, symbols + 16 * i)
            if kind & 0xe == 0 and description & 0x40:
                weak.add(data[strings + name:data.index(b'\0', strings + name)].decode())
    # GPU 驱动在这之前编译，它提供的接口用真的：显示一帧之前要等 GPU 画完
    gpu = ROOT / 'build/gts7l-gpu/exports.json'
    provided = set(json.loads(gpu.read_text())) if gpu.is_file() else set()
    absent = weak - defined - bindings.keys() - provided
    foreign = [name for name in absent if not name.startswith(('_native_', '_sheng_', '_qcom_'))]
    expect(not foreign, f'不认识的可选接口 {foreign}')
    calls = redirect_calls(ufs, objects[0], absent, '_native_legacy_backend_guard')

    bindings |= dict.fromkeys(absent, 0)
    assembly = OUT / 'bindings.S'
    assembly.write_text(''.join(f'.globl {name}\n.set {name}, {va:#x}\n'
                                for name, va in sorted({name: va for name, va in bindings.items() if name in undefined}.items())))
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot', '-c', assembly, '-o', OUT / 'bindings.o'], check=True)

    archive = OUT / 'libNativeLegacyDisplay.late.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects, OUT / 'bindings.o'], check=True)
    digest = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()  # noqa: E731
    sources = [original, presenter, *sorted(PACKAGE.glob('*.c*')), *sorted(original.parent.glob('*.h'))]
    (OUT / 'build-report.json').write_text(json.dumps(dict(
        archive_sha256=digest(archive), source_sha256={str(path.relative_to(ROOT)): digest(path) for path in sources},
        absent=sorted(absent)), indent=2) + '\n')
    print(f'{archive}：绑定 {len(bindings) - len(absent)} 个，可选功能 {len(absent)} 个没有提供（{calls} 处调用）')


if __name__ == '__main__':
    main()
