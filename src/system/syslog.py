#!/usr/bin/env python3
"""把 iPadOS 数据卷里的系统日志（tracev3）转成文本。

用法：syslog.py <从数据卷导出的 db 目录> [--process 名称,名称] [--errors]

日志正文只有编号和参数，格式字符串在 db/uuidtext 里：程序自己的按 UUID 存放，系统库的都在 dsc 里。
"""
import argparse
import bisect
import multiprocessing
import re
import struct
import sys
import uuid
from datetime import datetime, timezone
from pathlib import Path

LEVELS = {0: " ", 1: "i", 2: "d", 0x10: "E", 0x11: "F"}
WRITTEN = re.compile(rb"[^\0]")
KINDS = {2: "活动", 3: "trace", 4: "", 6: "signpost", 7: "丢失"}


def lz4(source, size):
    out, at = bytearray(), 0
    while at < len(source):
        token = source[at]
        at += 1
        count = token >> 4
        if count == 15:
            while True:
                count += source[at]
                at += 1
                if source[at - 1] != 255:
                    break
        out += source[at:at + count]
        at += count
        if at >= len(source):
            break
        distance = source[at] | source[at + 1] << 8
        at += 2
        count = (token & 15) + 4
        if token & 15 == 15:
            while True:
                count += source[at]
                at += 1
                if source[at - 1] != 255:
                    break
        start = len(out) - distance
        if distance >= count:
            out += out[start:start + count]
        else:
            for i in range(count):
                out.append(out[start + i])
    if len(out) != size:
        raise ValueError(f"解压后 {len(out)} 字节，应为 {size}")
    return bytes(out)


def unpack_blocks(data):
    out, at = bytearray(), 0
    while data[at:at + 4] != b"bv4$":
        magic, size = struct.unpack_from("<4sI", data, at)
        if magic == b"bv41":
            packed, = struct.unpack_from("<I", data, at + 8)
            out += lz4(data[at + 12:at + 12 + packed], size)
            at += 12 + packed
        elif magic == b"bv4-":
            out += data[at + 8:at + 8 + size]
            at += 8 + size
        else:
            raise ValueError(f"不认识的压缩块 {magic}")
    return bytes(out)


def chunks(data):
    at = 0
    while at + 16 <= len(data):
        tag, _, size = struct.unpack_from("<IIQ", data, at)
        yield tag, data[at + 16:at + 16 + size]
        at += 16 + size + 7 & ~7


def file_chunks(data):
    """日志文件里的各块。断电时没有写进去的部分是成片的 0，后面的块仍然完整，所以跳过去接着读。"""
    at = 0
    while at + 16 <= len(data):
        tag, kind, size = struct.unpack_from("<IIQ", data, at)
        if tag in (0x1000, 0x600b, 0x600d) and kind == 0x11 and at + 16 + size <= len(data):
            yield tag, data[at + 16:at + 16 + size]
            at += 16 + size + 7 & ~7
            continue
        written = WRITTEN.search(data, at + 8)
        at = written.start() & ~7 if written else len(data)


def boot_order(rows, clock):
    """各次开机的先后。timesync 按时间顺序记录每次开机；日志文件不行，旧的一次可能只剩下排在后面的文件里。"""
    present = dict.fromkeys(row[0] for row in rows)
    known = [boot for boot in clock if boot in present]
    return {boot: i for i, boot in enumerate([boot for boot in present if boot not in clock] + known)}


def text(data, at=0):
    end = data.find(b"\0", at)
    return data[at:end if end >= 0 else len(data)].decode("utf-8", "replace")


class Strings:
    """一个程序的格式字符串（uuidtext）。"""

    def __init__(self, path):
        self.data, self.ranges, self.name = b"", [], path.name[:8]
        if not path.is_file():
            return
        self.data = path.read_bytes()
        magic, _, _, count = struct.unpack_from("<4I", self.data)
        if magic != 0x66778899:
            return
        at = 16 + 8 * count
        for i in range(count):
            start, size = struct.unpack_from("<II", self.data, 16 + 8 * i)
            self.ranges.append((start, size, at))
            at += size
        self.name = text(self.data, at).rsplit("/", 1)[-1]

    def find(self, offset):
        for start, size, at in self.ranges:
            if start <= offset < start + size:
                return text(self.data, at + offset - start), self.name
        return None, self.name


class SharedCache:
    """系统库的格式字符串（dsc）。"""

    def __init__(self, path):
        self.data = data = path.read_bytes() if path.is_file() else b""
        self.ranges, self.images = [], []
        if data[:4] != b"hcsd":
            return
        major, _, ranges, images = struct.unpack_from("<HHII", data, 4)
        at = 16
        for _ in range(ranges):
            if major == 1:
                image, offset, where, size = struct.unpack_from("<4I", data, at)
                at += 16
            else:
                offset, where, size, image = struct.unpack_from("<QIIQ", data, at)
                at += 24
            self.ranges.append((offset, size, where, image))
        for _ in range(images):
            if major == 1:
                name, = struct.unpack_from("<I", data, at + 24)
                at += 28
            else:
                name, = struct.unpack_from("<I", data, at + 28)
                at += 32
            self.images.append(text(data, name).rsplit("/", 1)[-1])
        self.ranges.sort()
        self.starts = [r[0] for r in self.ranges]

    def find(self, offset):
        i = bisect.bisect_right(self.starts, offset) - 1 if self.ranges else -1
        if i >= 0:
            start, size, where, image = self.ranges[i]
            if offset < start + size:
                return text(self.data, where + offset - start), self.images[image]
        return None, "?"


class Catalog:
    def __init__(self, data):
        names, processes, count = struct.unpack_from("<HHH", data)
        body = data[24:]
        self.uuids = [body[i:i + 16].hex().upper() for i in range(0, names, 16)]
        self.processes = {}
        at = processes
        for _ in range(count):
            _, _, main, shared, first, second, pid, uid, _, images, _ = struct.unpack_from("<HHhhQIIIIII", body, at)
            at += 40
            loaded = []
            for _ in range(images):
                size, _, index = struct.unpack_from("<IIH", body, at)
                loaded.append((int.from_bytes(body[at + 10:at + 16], "little"), size, self.uuids[index]))
                at += 16
            entries, _ = struct.unpack_from("<II", body, at)
            at += 8
            subsystems = {}
            for _ in range(entries):
                number, subsystem, category = struct.unpack_from("<HHH", body, at)
                subsystems[number] = f"{text(body, names + subsystem)}:{text(body, names + category)}"
                at += 6
            at = at + 7 & ~7
            self.processes[first, second] = (pid, self.uuids[main], self.uuids[shared] if shared >= 0 else None, loaded, subsystems)


FORMAT = re.compile(r"%(?:\{([^}]*)\})?([-+ #0']*)(\*|\d+)?(?:\.(\*|\d+)?)?(hh|h|ll|l|q|t|z|j|L)?([@a-zA-Z%])")


def render(pattern, items):
    items = iter(items)

    def one(m):
        hint, flags, width, _, _, kind = m.groups()
        if kind == "%":
            return "%"
        if kind == "m":
            next(items, None)
            return "<errno>"
        item = next(items, None)
        while item and item[0] in (0x10, 0x12):   # 精度，不影响阅读
            item = next(items, None)
        if item is None:
            return "<缺少参数>"
        category, value = item
        if value is None:
            return "<private>"
        if isinstance(value, int):
            # 只有 0 补位影响阅读（例如分两半写的 64 位数），用空格对齐的宽度不管
            width = int(width) if width and width != "*" and "0" in flags and "-" not in flags else 0
            if kind in "di":
                bits = 8 * category if category in (1, 2, 4, 8) else 64
                return f"{value - (1 << bits) if value >> bits - 1 else value:0{width}d}"
            if kind in "xXp":
                return f"{value:#0{width}x}" if kind == "p" or "#" in flags else f"{value:0{width}x}"
            if kind in "fgeFGE":
                return f"{struct.unpack('<d', value.to_bytes(8, 'little'))[0]:g}"
            if kind == "c":
                return chr(value & 0xff)
            return f"{value:0{width}d}"
        if hint and "uuid_t" in hint and len(value) == 16:
            return str(uuid.UUID(bytes=value)).upper()
        if kind == "P":
            return value.hex()
        return value.split(b"\0")[0].decode("utf-8", "replace")
    return FORMAT.sub(one, pattern)


def read_items(data, private):
    if len(data) < 2:
        return []
    count, at, found = data[1], 2, []
    for _ in range(count):
        kind, size = data[at], data[at + 1]
        found.append((kind, data[at + 2:at + 2 + size]))
        at += 2 + size
    items = []
    for kind, body in found:
        if kind in (0x10, 0x12):
            items.append((kind, 0))
        elif kind in (0, 2):
            items.append((len(body), int.from_bytes(body, "little")))
        elif kind == 1 or len(body) != 4:
            items.append((kind, None))
        else:
            offset, size = struct.unpack("<HH", body)
            source = private if kind & 0xf in (1, 5) else data[at:]
            items.append((kind, None if source is None or kind & 0xf in (1, 5) and offset + size > len(source) else source[offset:offset + size]))
    return items


class Reader:
    def __init__(self, db):
        self.db, self.files, self.clock, self.damaged, boot = db, {}, {}, 0, None
        for path in sorted((db / "diagnostics/timesync").glob("*.timesync")):
            data, at = path.read_bytes(), 0
            while at < len(data):
                magic, size = struct.unpack_from("<HH", data, at)
                if size < 32:   # 没有正常关机时，文件后面是没写过的 0
                    break
                if magic == 0xbbb0:
                    boot = data[at + 8:at + 24]
                    numerator, denominator, wall = struct.unpack_from("<IIq", data, at + 24)
                    self.clock[boot] = [numerator / denominator, [(0, wall)]]
                elif boot:   # 新文件可以接着上一个文件里的那次启动
                    ticks, wall = struct.unpack_from("<Qq", data, at + 8)
                    self.clock[boot][1].append((ticks, wall))
                at += size

    def wall(self, boot, ticks):
        if boot not in self.clock:
            return ticks / 24e6
        scale, points = self.clock[boot]
        base, wall = points[max(0, bisect.bisect_right([p[0] for p in points], ticks) - 1)]
        return (wall + (ticks - base) * scale) / 1e9

    def strings(self, name, shared=False):
        if (name, shared) not in self.files:
            path = self.db / "uuidtext" / (f"dsc/{name}" if shared else f"{name[:2]}/{name[2:]}")
            self.files[name, shared] = SharedCache(path) if shared else Strings(path)
        return self.files[name, shared]

    def entries(self, path):
        boot, catalog, large = None, None, {}
        for tag, data in file_chunks(path.read_bytes()):
            if tag == 0x1000:
                boot = data[data.index(b"\x02\x61\0\0") + 8:][:16]
            elif tag == 0x600b:
                catalog, large = Catalog(data), {}
            elif tag == 0x600d:
                try:
                    blocks = unpack_blocks(data)
                except (ValueError, struct.error, IndexError):   # 块的中间有没写进去的部分
                    self.damaged += 1
                    continue
                for kind, body in chunks(blocks):
                    if kind == 0x6002:
                        first, second = struct.unpack_from("<QI", body)
                        index, public, private = struct.unpack_from("<IHH", body, 24)
                        large[first, second, index] = (body[32:32 + public], body[32 + public:32 + public + private])
                    elif kind == 0x6001:
                        yield from self.firehose(boot, catalog, body, large)

    def firehose(self, boot, catalog, body, large):
        first, second = struct.unpack_from("<QI", body)
        size, virtual = struct.unpack_from("<HH", body, 16)
        base, = struct.unpack_from("<Q", body, 24)
        process = catalog.processes.get((first, second))
        private = body[len(body) - (0x1000 - virtual):] if virtual != 0x1000 else b""
        at, end = 32, 16 + size
        while at + 24 <= end:
            kind, level, flags, where, thread, low, high, length = struct.unpack_from("<BBHIQIHH", body, at)
            data = body[at + 24:at + 24 + length]
            at += 24 + length + 7 & ~7
            if kind == 0:
                break
            when = self.wall(boot, base + (high << 32 | low))
            if kind == 7 or process is None:
                continue
            try:
                message, library, subsystem = self.message(process, kind, flags, where, data, private, (first, second), large)
            except (struct.error, IndexError):
                message, library, subsystem = f"<无法解读 {kind} {flags:#x}>", "?", ""
            yield boot, when, process[0], self.strings(process[1]).name, thread, level, KINDS.get(kind, "?"), library, subsystem, message

    def message(self, process, kind, flags, where, data, private, owner, large):
        _, main, shared, loaded, subsystems = process
        at, subsystem, name = 0, "", None
        if flags & 1:
            at += 8
        if kind == 2:
            # 活动：可能还有另外两个活动编号
            at += (8 if flags & 0x10 else 0) + 8 + (8 if flags & 0x200 else 0)
        if flags & 0x100:
            offset, size = struct.unpack_from("<HH", data, at)
            private = private[max(0, offset - (0x1000 - len(private))):][:size]
            at += 4
        at += 4
        source, high = flags & 0xe, 0
        if flags & 0x20 and source != 8:
            high, = struct.unpack_from("<H", data, at)
            at += 2
        if source == 0xc:
            high, = struct.unpack_from("<H", data, at)
            at += 2
        elif source == 8:
            high, = struct.unpack_from("<H", data, at)
            at += 2
        elif source == 0xa:
            name = data[at:at + 16].hex().upper()
            at += 16
        if kind == 6:
            subsystem_at = flags & 0x200
            if subsystem_at:
                subsystem = subsystems.get(struct.unpack_from("<H", data, at)[0], "")
                at += 2
            at += 8
        elif kind == 4 and flags & 0x200:
            subsystem = subsystems.get(struct.unpack_from("<H", data, at)[0], "")
            at += 2
        if flags & 0x400:
            at += 1
        items = None
        if flags & 0x800:
            index, = struct.unpack_from("<H", data, at)
            at += 2
            body, hidden = large.get((*owner, index), (b"", b""))
            items = read_items(body, hidden)
        if kind == 6 and flags & 0x8000:
            at += 4 + (2 if flags & 0x20 else 0)
        if where >> 31:
            pattern, library = "%s", "?"
        elif source in (4, 0xc):
            pattern, library = self.strings(shared, True).find((high << (31 if source == 0xc else 32)) + where) if shared else (None, "?")
            if pattern is None and high and shared:
                pattern, library = self.strings(shared, True).find((high << 32) + where)
        elif source == 0xa:
            pattern, library = self.strings(name).find(where)
        elif source == 8:
            address = high << 32 | where
            image = next(((start, u) for start, size, u in loaded if start <= address < start + size), None)
            pattern, library = self.strings(image[1]).find(address - image[0]) if image else (None, "?")
        else:
            pattern, library = self.strings(main).find(where)
        if items is None:
            items = read_items(data[at:], private) if kind != 2 else []
        if pattern is None:
            return f"<没有格式字符串 {source:#x} {high:#x}:{where:#x}> " + " ".join(
                v.split(b"\0")[0].decode("utf-8", "replace") if isinstance(v, bytes) else str(v) for _, v in items), library, subsystem
        return render(pattern, items), library, subsystem


def names_from_launchd(db):
    """logd 没来得及保存名称表时，从 launchd 的日志按进程号查名称。"""
    path = db.parent / "log/com.apple.xpc.launchd/launchd.log"
    data = path.read_bytes().decode("utf-8", "replace") if path.is_file() else ""
    return {int(pid): name for name, pid in re.findall(r"Successfully spawned (\S+)\[(\d+)\]", data)}


def decode(path):
    """解码一个文件，在单独的进程里运行。返回各条记录和出错说明。"""
    rows, reader = [], Reader(path.parents[2])
    try:
        for row in reader.entries(path):
            rows.append(row)
    except (ValueError, struct.error, IndexError) as error:   # 没写完的文件
        return rows, f"{path.name}：后面的内容读不出来（{error}）"
    return rows, f"{path.name}：有 {reader.damaged} 块损坏，已跳过" if reader.damaged else None


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("db", type=Path)
    p.add_argument("--process", help="只看这些程序，逗号分隔")
    p.add_argument("--errors", action="store_true", help="只看错误")
    p.add_argument("--boot", type=int, help="只看第几次开机，-1 是最近一次。平板没有真实时钟，每次开机的时间都从同一刻算起")
    a = p.parse_args()
    wanted = set(a.process.split(",")) if a.process else None
    paths = [path for folder in ("Persist", "Special", "HighVolume", "Signpost")
             for path in sorted((a.db / "diagnostics" / folder).glob("*.tracev3"))]
    rows = []
    with multiprocessing.Pool() as pool:
        for part, problem in pool.imap(decode, paths, chunksize=1):
            rows += part
            if problem:
                print(problem, file=sys.stderr)
    boots = boot_order(rows, Reader(a.db).clock)
    if a.boot is not None:
        rows = [row for row in rows if boots[row[0]] == a.boot % len(boots)]
    rows.sort(key=lambda row: (boots[row[0]], row[1]))
    known = names_from_launchd(a.db)
    for _, when, pid, name, thread, level, kind, library, subsystem, message in rows:
        if re.fullmatch("[0-9A-F]{8}", name):
            name = "kernel" if pid == 0 else known.get(pid, name)
        if wanted and name not in wanted or a.errors and level < 0x10:
            continue
        clock = datetime.fromtimestamp(when, timezone.utc).strftime("%H:%M:%S.%f")[:-3]
        print(f"{clock} {LEVELS.get(level, '?')} {name}[{pid}:{thread:x}]{' ' + kind if kind else ''} ({library}) [{subsystem}] {message}")


if __name__ == "__main__":
    main()
