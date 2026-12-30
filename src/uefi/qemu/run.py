#!/usr/bin/env python3
"""在 QEMU 里启动 boot 镜像，上机之前检查固件到内核交接的流程。

用法：run.py <boot.img> <输出目录> [--seconds 40] [--kernel kernel.macho] [--profile]

内存地址与 SM-T870 相同，设备树和 ramdisk 放在 ABL 实际使用的位置。
结束时保存屏幕画面（screen.png）、ramoops 日志（console.log）和内核窗口的内存（xnu.raw）。
给出 --kernel 时，把内核里的异常地址换成函数名，并找出 panic 信息。
能验证：SEC、内存表、DXE、ramdisk、菜单、DarwinBoot。不能验证：真机的屏幕、GIC、看门狗和 ABL 本身。
boot 镜像里的固件要用 QEMU_TEST=1 编译。
"""
import argparse
import bisect
import collections
import importlib.util
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import time
import zlib
from pathlib import Path

KERNEL, RAM_TOP = 0xA0080000, 0xB0000000
SCREEN, WIDTH, HEIGHT = 0x9C000000, 1600, 2560
CONSOLE, CONSOLE_SIZE = 0x9FA40000, 0x40000
XNU, XNU_SIZE = 0xC0000000, 0x38000000   # 内核窗口的开头，内核和日志缓冲区在这里


def split(image):
    b = image.read_bytes()
    kernel, _, ramdisk, _, _, _, _, page, version = struct.unpack_from("<9I", b, 8)
    blob = b[page : page + kernel]
    d = zlib.decompressobj(31)
    shim = d.decompress(blob)
    start = page + -(-kernel // page) * page
    if version == 2:   # 双系统镜像（src/dualboot）：设备树单独存放，有多份
        spec = importlib.util.spec_from_file_location("select_dtb", Path(__file__).resolve().parents[1] / "select-dtb.py")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return shim, module.select(b), b[start : start + ramdisk]
    return shim, d.unused_data, b[start : start + ramdisk]


def write_png(path, raw, step=1):
    """step 大于 1 时每隔 step 个像素取一个，得到缩小的图。"""
    width, height = WIDTH // step, HEIGHT // step
    rows = bytearray()
    for y in range(height):
        line = raw[y * step * WIDTH * 4 : (y * step + 1) * WIDTH * 4]
        rgb = bytearray(width * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = line[2 :: 4 * step], line[1 :: 4 * step], line[0 :: 4 * step]
        rows += b"\0" + rgb
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
                     + chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b""))


class Monitor:
    reason = "停止"

    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        for _ in range(50):
            try:
                self.s.connect(str(path))
                break
            except OSError:
                time.sleep(0.1)
        self.f = self.s.makefile("rw")
        self.f.readline()
        self.call("qmp_capabilities")

    def call(self, name, **arguments):
        self.f.write(json.dumps({"execute": name, "arguments": arguments}) + "\n")
        self.f.flush()
        while True:
            r = json.loads(self.f.readline())
            if "return" in r or "error" in r:
                return r
            if r.get("event") == "SHUTDOWN":
                self.reason = {"guest-shutdown": "断电", "guest-reset": "重启"}.get(r["data"].get("reason"), "停止")


def report_writes(base, overlay):
    """列出覆盖层里被写过的内容分别落在哪个 GPT 分区。base 是没有被改动的原镜像。
    写到 ipados-data 的内容另存为 data-after.img（稀疏文件），可以用 src/system/apfs.py 查看。"""
    with open(base, "rb") as f:
        f.seek(2 * 4096)
        table = f.read(128 * 128)
    parts = [(*struct.unpack_from("<QQ", table, i + 32), table[i + 56 : i + 128].decode("utf-16-le").rstrip("\0"))
             for i in range(0, len(table), 128) if table[i : i + 16] != bytes(16)]
    # ipados-hashes 末尾留给重启记录的 64 块单独算，见 package/Gts7lUfs 的 prepareRecord。最后一块属于启动菜单
    place = next((b - 64 for a, b, name in parts if name == "ipados-hashes" and b - a >= 64), None)
    record = bytearray(64 * 4096)
    written = collections.Counter()
    data = next(((a, b) for a, b, name in parts if name == "ipados-data"), None)
    after = open(overlay.parent / "data-after.img", "wb") if data else None
    if after:
        first_byte, end = data[0] * 4096, (data[1] + 1) * 4096
        after.truncate(end - first_byte)
        with open(base, "rb") as f:
            at = first_byte
            while at < end:
                try:
                    at = os.lseek(f.fileno(), at, os.SEEK_DATA)
                except OSError:   # 后面没有内容了
                    break
                stop = min(os.lseek(f.fileno(), at, os.SEEK_HOLE), end)
                while at < stop:
                    chunk = os.pread(f.fileno(), min(1 << 20, stop - at), at)
                    os.pwrite(after.fileno(), chunk, at - first_byte)
                    at += len(chunk)
    with open(overlay, "rb") as f:
        head = f.read(104)
        bits, count, first = struct.unpack_from(">I", head, 20)[0], struct.unpack_from(">I", head, 36)[0], struct.unpack_from(">Q", head, 40)[0]
        cluster, mask = 1 << bits, 0x00FFFFFFFFFFFE00
        f.seek(first)
        for n, l1 in enumerate(struct.unpack(f">{count}Q", f.read(8 * count))):
            if not l1 & mask:
                continue
            f.seek(l1 & mask)
            for m, l2 in enumerate(struct.unpack(f">{cluster // 8}Q", f.read(cluster))):
                if not l2:
                    continue
                at = (n * (cluster // 8) + m) * cluster // 4096
                f_at = f.tell()
                f.seek(l2 & mask)
                new = f.read(cluster)
                f.seek(f_at)
                with open(base, "rb") as original:
                    original.seek(at * 4096)
                    old = original.read(cluster).ljust(cluster, b"\0")
                # 一簇有多个块，覆盖层会连同旁边没写过的块一起复制，所以逐块比较
                for k in range(cluster // 4096):
                    if new[k * 4096 : k * 4096 + 4096] != old[k * 4096 : k * 4096 + 4096]:
                        if place is not None and place <= at + k < place + 64:
                            written["重启记录"] += 1
                            record[(at + k - place) * 4096 : (at + k - place + 1) * 4096] = new[k * 4096 : k * 4096 + 4096]
                            continue
                        written[next((name for a, b, name in parts if a <= at + k <= b), "分区之外")] += 1
                        if after and data[0] <= at + k <= data[1]:
                            os.pwrite(after.fileno(), new[k * 4096 : k * 4096 + 4096], (at + k - data[0]) * 4096)
    if written["重启记录"]:
        (overlay.parent / "record.txt").write_bytes(record.rstrip(b"\n") + b"\n")
    print("改动过的块：" + ("，".join(f"{name} {n}" for name, n in written.items() if n) or "没有"))
    return set(written)


def backtrace(monitor, frame, cpu=0):
    """沿帧指针向上走，返回各层的返回地址。"""
    result = []
    while frame and len(result) < 32:
        text = monitor.call("human-monitor-command", **{"command-line": f"x /2gx {frame:#x}", "cpu-index": cpu})["return"]
        values = re.findall(r"0x([0-9a-f]{16})", text)
        if len(values) < 2:
            break
        frame, address = (int(v, 16) for v in values[-2:])
        # 返回地址可能带指针认证签名，内核地址的高位恒为 1
        result.append(address | 0xFFFFFF8000000000)
    return result


def save_console(monitor, out):
    """取出 ramoops 里的日志，写到 console.log。"""
    monitor.call("pmemsave", val=CONSOLE, size=CONSOLE_SIZE, filename=str(out / "console.raw"))
    raw = (out / "console.raw").read_bytes()
    signature, start, size = struct.unpack_from("<III", raw)
    if signature != 0x43474244:
        return 0
    data = raw[12:]
    log = data[:size] if size < len(data) else data[start:] + data[:start]
    (out / "console.log").write_bytes(log)
    return len(log)


def kernel_log(monitor, out):
    """取出内核的消息缓冲区（bsd/sys/msgbuf.h 的 struct msgbuf）。"""
    memory = (out / "xnu.raw").read_bytes()
    for m in re.finditer(struct.pack("<I", 0x063061), memory):
        if m.start() % 8 or m.start() + 24 > len(memory):
            continue
        _, size, write, _, text = struct.unpack_from("<iiiiQ", memory, m.start())
        if 0x1000 <= size <= 0x1000000 and 0 <= write < size and text >> 39 == 0x1FFFFFF:
            # 正在重启的核心已经关闭地址转换，换一个核心读
            for cpu in range(8):
                (out / "kernel.raw").unlink(missing_ok=True)
                if "return" in monitor.call("memsave", val=text, size=size, filename=str(out / "kernel.raw"), **{"cpu-index": cpu}):
                    break
            raw = (out / "kernel.raw").read_bytes()
            if not raw:
                continue
            log = (raw[write:] + raw[:write]).replace(b"\0", b"")
            (out / "kernel.log").write_bytes(log)
            print(f"内核日志 {len(log)} 字节 -> {out / 'kernel.log'}")
            return
    print("没有找到内核日志")


def kernel_symbols(kernel):
    names = subprocess.run(["llvm-nm", "-n", kernel], capture_output=True, text=True, check=True).stdout
    return [(int(f[0], 16), f[2]) for f in map(str.split, names.splitlines()) if len(f) == 3 and f[0].startswith("ffff")]


def read_registers(monitor, cpu=0):
    return monitor.call("human-monitor-command", **{"command-line": "info registers", "cpu-index": cpu})["return"]


def sample_stacks(monitor, symbols, stacks):
    """暂停一下，记录每个忙碌 CPU 的内核调用栈（函数名，由内到外）。"""
    starts = [a for a, _ in symbols]
    monitor.call("stop")
    for cpu in range(8):
        registers = read_registers(monitor, cpu)
        pc, x30, x29 = (int(m[1], 16) if (m := re.search(name + "=([0-9a-f]+)", registers)) else 0 for name in ("PC", "X30", "X29"))
        if pc >> 39 != 0x1FFFFFF:
            continue
        # Apple 的预链接扩展没有符号，地址在内核自己的代码之前，写成十六进制
        names = [symbols[i][1] if (i := bisect.bisect_right(starts, x) - 1) >= 0 and x - starts[i] < 0x20000 else hex(x)
                 for x in [pc, x30 | 0xFFFFFF8000000000, *backtrace(monitor, x29, cpu)]]
        if not {"_idle_thread", "_machine_idle", "_processor_idle"} & set(names):
            stacks[tuple(names)] += 1
    monitor.call("cont")


def explain_kernel(symbols, out, registers, frames):
    """列出内核最后几次异常所在的函数，以及内存里的 panic 文本。"""
    starts = [a for a, _ in symbols]

    def name(address):
        i = bisect.bisect_right(starts, address) - 1
        return f"{address:#x} {symbols[i][1]}+{address - starts[i]:#x}" if i >= 0 else hex(address)

    # 从核反复异常时这个文件有几百 MB，只看末尾
    with open(out / "qemu.log", "rb") as f:
        f.seek(max(0, (out / "qemu.log").stat().st_size - 2_000_000))
        log = f.read().decode(errors="replace")
    faults = re.findall(r"Taking exception \d+ \[([^\]]+)\].*?ESR (\S+)(?:\n\.\.\.with FAR (\S+))?.*?ELR (0xf\w+)", log, re.S)
    faults = [f for f in faults if f[0] != "IRQ"]
    print(f"内核异常 {len(faults)} 次，最后几次：")
    for kind, esr, far, elr in faults[-4:]:
        print(f"  {kind} ESR {esr} FAR {far or '-'} 位于 {name(int(elr, 16))}")
    for register in ("PC", "X30"):
        print(f"  {register} {name(int(re.search(register + '=([0-9a-f]+)', registers)[1], 16))}")
    print("调用栈：")
    for address in frames:
        print(f"  {name(address)}")
    memory = (out / "xnu.raw").read_bytes()
    found = {memory[m.start() : m.start() + 1500].split(b"\0")[0] for m in re.finditer(rb"panic\(cpu \d", memory)}
    for text in found:
        print("--- panic\n" + text.decode(errors="replace"))
    (out / "xnu.raw").unlink()


def main():
    p = argparse.ArgumentParser()
    p.add_argument("image", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--seconds", type=int, default=40)
    p.add_argument("--kernel", type=Path)
    p.add_argument("--ufs", type=Path, action="append", default=[], help="作为 UFS 逻辑单元接入的磁盘镜像，可多次给出")
    p.add_argument("--state", type=Path, help="以前一次运行留下的 lu0.qcow2：从那时的磁盘状态继续，省去十几分钟的首次开机准备。与 --overlay 一起用")
    p.add_argument("--overlay", action="store_true", help="第一个磁盘的写入放进 lu0.qcow2，不改动原镜像，结束后检查只写过 ipados-data 和重启记录的位置")
    p.add_argument("--profile", action="store_true", help="每半秒记录一次各 CPU 的调用栈，写到 stacks.txt；需要 --kernel")
    p.add_argument("--slot", type=int, default=0, help="引导器随机选的内核位置：0 到 63，每格 32 KiB")
    p.add_argument("--shots", type=int, default=0, help="每隔这么多秒更新一次 console.log，并保存一张缩小的屏幕画面 shot-<秒>.png（画面没变时不保存）")
    a = p.parse_args()
    entry = KERNEL + a.slot * 0x8000
    symbols = kernel_symbols(a.kernel) if a.kernel else []
    trap = next(((v, symbols[i + 1][0]) for i, (v, n) in enumerate(symbols) if n == "_handle_debugger_trap"), (0, 0))
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=True)

    shim, tree, ramdisk = split(a.image)
    top = RAM_TOP - 0x1000
    initrd = (top - len(ramdisk)) & ~0xFFF
    device_tree = (initrd - 0x201000) & ~0xFFF
    dtb = out / "abl.dtb"
    dtb.write_bytes(tree)
    subprocess.run(["fdtput", "-c", dtb, "/chosen"], check=False, stderr=subprocess.DEVNULL)
    for name, value in (("linux,initrd-start", initrd), ("linux,initrd-end", initrd + len(ramdisk))):
        subprocess.run(["fdtput", "-t", "x", dtb, "/chosen", name, hex(value >> 32), hex(value & 0xFFFFFFFF)], check=True)
    (out / "kernel.bin").write_bytes(shim)
    (out / "ramdisk.bin").write_bytes(ramdisk)
    subprocess.run(["clang", "--target=aarch64-none-elf", "-march=armv8.2-a", "-nostdlib", "-fuse-ld=lld", "-Wl,-Ttext=0x40100000", "-Wl,-e,_start",
                    f"-DKERNEL={entry:#x}", *(["-DUFS"] if a.ufs else []), f"-DDEVICE_TREE={device_tree:#x}", Path(__file__).with_name("abl.S"), "-o", out / "abl.elf"], check=True)
    print(f"设备树 {device_tree:#x}，ramdisk {initrd:#x}，{len(ramdisk)} 字节")

    state = a.overlay and a.state
    if state:
        shutil.copyfile(state, out / "lu0.qcow2")
    sock = out / "qmp.sock"
    sock.unlink(missing_ok=True)
    load = lambda f, addr: ["-device", f"loader,file={out / f},addr={addr:#x},force-raw=on"]
    # 逐条记录异常的日志每分钟约 100 MB，长时间运行时不记
    # 计时器的频率要与 SM8250 相同。QEMU 默认 62.5 MHz，系统里的时间会快 3.26 倍，电脑一忙，磁盘命令就超时，数据卷随之停用
    qemu = subprocess.Popen(["qemu-system-aarch64", "-M", "virt,gic-version=3,virtualization=on", "-cpu", "cortex-a76,cntfrq=19200000", "-smp", "8", "-m", "9G",
                             "-nic", "none", "-display", "none", "-serial", "none", "-monitor", "none", "-no-reboot", "-no-shutdown", "-qmp", f"unix:{sock},server=on,wait=off",
                             "-d", "int,guest_errors,unimp" if a.seconds <= 300 else "guest_errors", "-D", str(out / "qemu.log"),
                             *load("kernel.bin", entry), *load("abl.dtb", device_tree), *load("ramdisk.bin", initrd),
                             "-device", f"loader,file={out / 'abl.elf'},cpu-num=0",
                             *(["-device", "ufs,id=ufs0,serial=test,addr=5"] if a.ufs else []),
                             *(x for i, disk in enumerate(a.ufs) for x in ("-drive", f"if=none,id=lu{i}," + (f"file={out / 'lu0.qcow2'},format=qcow2,backing.file.locking=off" if state and i == 0 else
                                                                                                     f"file={disk},format=raw" + (",file.locking=off" if a.overlay else "")),
                                                                           "-device", f"ufs-lu,bus=ufs0,drive=lu{i},lun={i}"))])
    try:
        monitor = Monitor(sock)
        if a.overlay and not state:
            (out / "lu0.qcow2").unlink(missing_ok=True)
            answer = monitor.call("blockdev-snapshot-sync", device="lu0", format="qcow2", **{"snapshot-file": str(out / "lu0.qcow2")})
            if "error" in answer:
                raise SystemExit(f"不能建立覆盖层：{answer['error']}")
        stopped = 0
        stacks = collections.Counter()
        for old in out.glob("shot-*.png"):
            old.unlink()
        started, shot, previous = time.monotonic(), 0, b""
        while (elapsed := time.monotonic() - started) < a.seconds:
            if qemu.poll() is not None:
                raise SystemExit("QEMU 提前退出")
            time.sleep(0.5)
            if a.shots and elapsed // a.shots > shot:
                shot = elapsed // a.shots
                save_console(monitor, out)
                monitor.call("pmemsave", val=SCREEN, size=WIDTH * HEIGHT * 4, filename=str(out / "screen.raw"))
                if (raw := (out / "screen.raw").read_bytes()) != previous:
                    write_png(out / f"shot-{int(elapsed):04}.png", raw, 4)
                    previous = raw
            # -no-reboot 加 -no-shutdown：系统请求重启时 QEMU 停住，内存还在，照常收集日志
            if monitor.call("query-status")["return"]["status"] == "shutdown":
                print(f"系统请求了{monitor.reason}，启动后 {elapsed:.0f} 秒")
                break
            # 内核 panic 后一直停在 handle_debugger_trap，连续两次看到就不必再等
            pc = int(re.search(r"PC=([0-9a-f]+)", read_registers(monitor))[1], 16)
            stopped = stopped + 1 if trap[0] <= pc < trap[1] else 0
            if stopped == 2:
                break
            if a.profile and pc >> 39 == 0x1FFFFFF:
                sample_stacks(monitor, symbols, stacks)
        monitor.call("stop")
        registers = read_registers(monitor)
        frames = backtrace(monitor, int(re.search(r"X29=([0-9a-f]+)", registers)[1], 16))
        for name, addr, size in (("screen.raw", SCREEN, WIDTH * HEIGHT * 4), ("xnu.raw", XNU, XNU_SIZE)):
            monitor.call("pmemsave", val=addr, size=size, filename=str(out / name))
        console = save_console(monitor, out)
        kernel_log(monitor, out)
        if a.overlay:
            monitor.call("quit")   # 正常退出，覆盖层的元数据才会写完整
            qemu.wait(timeout=30)
    finally:
        qemu.kill()
        qemu.wait()

    if a.profile:
        (out / "stacks.txt").write_text("".join(f"{n}\t{' < '.join(k)}\n" for k, n in stacks.most_common()))
    write_png(out / "screen.png", (out / "screen.raw").read_bytes())
    if not console:
        raise SystemExit("ramoops 里没有日志")
    print(f"日志 {console} 字节 -> {out / 'console.log'}")
    if a.overlay and not report_writes(a.ufs[0], out / "lu0.qcow2") <= {"ipados-data", "重启记录"}:
        raise SystemExit("写到了不该写的位置")
    if a.kernel:
        explain_kernel(symbols, out, registers, frames)


if __name__ == "__main__":
    main()
