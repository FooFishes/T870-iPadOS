#!/usr/bin/env python3
"""把内核日志里 STUCK、THREAD 和 FROM 行（见 Gts7lPlatform/SyscallTrace.cpp）的地址换成函数名。

用法：stuck.py <日志> <dyld 缓存目录> [程序文件...]
  日志        内核日志或 ramoops 日志
  dyld 缓存   从 SystemOS 卷导出的 dyld_shared_cache_arm64e* 所在目录
  程序文件    可选，用来解读程序自己的地址，文件名要与程序名相同
"""
import bisect
import mmap
import re
import struct
import sys
from pathlib import Path

NAMES = {-47: "_mach_msg2_trap", -31: "_mach_msg_trap", -36: "_semaphore_wait_trap", 515: "___ulock_wait", 544: "___ulock_wait2",
         301: "___psynch_mutexwait", 305: "___psynch_cvwait", 368: "___workq_kernreturn", 374: "_kevent_qos", 375: "_kevent_id",
         220: "_getattrlist"}


def text(data, at):
    return data[at:data.find(b"\0", at)].decode("utf-8", "replace")


class Table:
    """一个映像的函数表"""

    def __init__(self, symbols):
        self.symbols = sorted(set(symbols))
        self.starts = [a for a, _ in self.symbols]

    def find(self, address):
        i = bisect.bisect_right(self.starts, address) - 1
        return f"{self.symbols[i][1]}+{address - self.starts[i]:#x}" if i >= 0 else hex(address)


def commands(data, at):
    count, = struct.unpack_from("<I", data, at + 16)
    at += 32
    for _ in range(count):
        kind, size = struct.unpack_from("<II", data, at)
        yield kind, at
        at += size


def nlist(data, at, count, strings):
    for i in range(count):
        name, kind, _, _, value = struct.unpack_from("<IBBHQ", data, at + 16 * i)
        if kind & 0xe0 == 0 and kind & 0xe == 0xe:
            yield value, text(data, strings + name)


class Cache:
    def __init__(self, folder):
        self.maps, self.tables = [], {}
        main = next(p for p in sorted(folder.glob("dyld_shared_cache_arm64*")) if "." not in p.name)
        for path in sorted(folder.glob(main.name + "*")):
            if path.suffix == ".map":
                continue
            with open(path, "rb") as f:
                data = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            if path.suffix == ".symbols":
                self.local = data
                continue
            at, count = struct.unpack_from("<II", data, 16)
            self.maps += [(*struct.unpack_from("<QQQ", data, at + 32 * i), data) for i in range(count)]
            if path == main:
                self.main = data
        self.base = min(m[0] for m in self.maps)
        at, count = struct.unpack_from("<II", self.main, 0x1C0)
        self.images = []
        for i in range(count):
            address, _, _, name = struct.unpack_from("<QQQI", self.main, at + 32 * i)
            data, where = self.locate(address)
            for kind, command in commands(data, where):
                if kind == 0x19 and data[command + 8:command + 24].rstrip(b"\0") == b"__TEXT":
                    start, size = struct.unpack_from("<QQ", data, command + 24)
                    self.images.append((start, size, text(self.main, name).rsplit("/", 1)[-1]))
        self.images.sort()
        at, size = struct.unpack_from("<QQ", self.local, 0x48)
        nlists, _, strings, _, entries, count = struct.unpack_from("<6I", self.local, at)
        self.locals = {offset: (at + nlists + 16 * first, number, at + strings) for offset, first, number in
                       (struct.unpack_from("<QII", self.local, at + entries + 16 * i) for i in range(count))}

    def locate(self, address):
        for start, size, offset, data in self.maps:
            if start <= address < start + size:
                return data, offset + address - start
        raise KeyError(hex(address))

    def table(self, start):
        if start not in self.tables:
            data, where = self.locate(start)
            symbols, linkedit = [], None
            for kind, command in commands(data, where):
                if kind == 0x19 and data[command + 8:command + 24].rstrip(b"\0") == b"__LINKEDIT":
                    address, _, offset = struct.unpack_from("<QQQ", data, command + 24)
                    linkedit = self.locate(address)[0]
                elif kind == 2:
                    at, count, strings = struct.unpack_from("<3I", data, command + 8)
                    symbols += nlist(linkedit, at, count, strings)
            if start - self.base in self.locals:
                symbols += nlist(self.local, *self.locals[start - self.base])
            self.tables[start] = Table(symbols)
        return self.tables[start]

    def find(self, address):
        i = bisect.bisect_right(self.images, (address, 1 << 64, "")) - 1
        if i < 0 or address >= self.images[i][0] + self.images[i][1]:
            return None
        return f"{self.images[i][2]}`{self.table(self.images[i][0]).find(address)}"

    def symbol(self, image, name):
        start = next(s for s, _, n in self.images if n == image)
        return next((a for a, n in self.table(start).symbols if n == name), None)


class Program:
    def __init__(self, path):
        data = path.read_bytes()
        if data[:4] == b"\xca\xfe\xba\xbe":
            data = data[struct.unpack_from(">I", data, 16)[0]:]
        self.data, self.sections, symbols = data, [], []
        for kind, at in commands(data, 0):
            if kind == 0x19 and data[at + 8:at + 24].rstrip(b"\0") == b"__TEXT":
                self.start, self.size = struct.unpack_from("<QQ", data, at + 24)
            elif kind == 2:
                symbols += nlist(data, *struct.unpack_from("<3I", data, at + 8))
        self.table = Table(symbols) if symbols else None

    def slide(self, addresses):
        """返回地址的前一条指令必须是调用，据此找出唯一合理的加载位置。"""
        def call(offset):
            if not 4 <= offset < self.size:
                return False
            word, = struct.unpack_from("<I", self.data, offset - 4)
            return word >> 26 == 0x25 or word & 0xFFFFF800 == 0xD63F0800 or word & 0xFFFFFC1F == 0xD63F0000
        low = min(addresses) & ~0x3FFF
        found = [s for s in range(low - self.size & ~0x3FFF, low + 0x4000, 0x4000) if all(call(a - s) for a in addresses)]
        return found[0] if len(found) == 1 else None


def main():
    log = Path(sys.argv[1]).read_bytes().replace(b"\r", b"").decode("utf-8", "replace")
    cache = Cache(Path(sys.argv[2]))
    programs = {Path(p).name: Program(Path(p)) for p in sys.argv[3:]}
    rows = []
    for m in re.finditer(r"(?:STUCK|THREAD in|THREAD out|FROM) (\S+)\[(\d+):(\w+)\] (-?\d+)\(([^)]*)\) (\d+)s:((?: [0-9a-f]+)+)", log):
        rows.append((m[1], int(m[2]), m[3], int(m[4]), m[5], int(m[6]), [int(x, 16) for x in m[7].split()]))
    slides = {frames[0] - 8 - cache.symbol("libsystem_kernel.dylib", NAMES[code]) for _, _, _, code, _, _, frames in rows if code in NAMES}
    slides = {s for s in slides if s & 0x3FFF == 0 and 0 <= s < 1 << 32}
    if len(slides) != 1:
        sys.exit(f"共享缓存的偏移不唯一：{[hex(s) for s in slides]}")
    slide = slides.pop()
    print(f"共享缓存偏移 {slide:#x}")
    own = {}
    for name, _, _, _, _, _, frames in rows:
        own.setdefault(name, set()).update(f for f in frames[2:] if cache.find(f - slide) is None)
    offsets = {name: programs[name].slide(own[name]) for name in own if own[name] and name in programs}
    for name, pid, thread, code, arguments, seconds, frames in rows:
        print(f"\n{name}[{pid}:{thread}] 调用 {code}({arguments})，{seconds} 秒")
        for f in frames:
            where = cache.find(f - slide)
            if where is None:
                offset = offsets.get(name)
                program = programs.get(name)
                where = f"{name}+{f - offset:#x}" + (f" {program.table.find(f - offset + program.start)}" if program.table else "") if offset else hex(f)
            print(f"    {where}")


if __name__ == "__main__":
    main()
