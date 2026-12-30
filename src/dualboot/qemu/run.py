#!/usr/bin/env python3
"""在 QEMU 里检查双系统镜像的菜单和安卓分支。镜像要用 build.py --qemu 生成。在 WSL 里运行。

用法：run.py <双系统镜像> <安卓 boot 备份.img> <输出目录> <场景> [选项]
场景：
  timeout    没有按键，倒计时结束启动默认项（镜像的默认项应当是安卓）
  keys       用音量键选中安卓，再按电源键
  recovery   选择 Recovery。测试环境里写不成标记，应当拒绝重启并回到菜单，然后启动安卓
  fault      菜单运行时强行制造异常，应当启动安卓
  direct     对照：<双系统镜像> 换成安卓备份本身，不经过选择程序，配合 --linux 使用
  record     用 --disk 给出的磁盘。先用按键选安卓，检查磁盘上的记录被改写并且没有改动别处

其他场景也可以给 --disk，这时要求磁盘没有被改动。

每个场景都停在安卓内核的第一条指令，检查寄存器、内核、ramdisk 和设备树与直接启动时完全一样，再放开运行，
在内存里找内核的版本信息。选项 --tree 指定设备树（例如从真机取得的），--slot 是引导器随机选的内核位置。

iPadOS 分支用 src/uefi/qemu/run.py 检查，它能直接运行双系统镜像。
"""
import argparse
import importlib.util
import re
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
UEFI = HERE.parents[1] / "uefi"


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


launcher = module("launcher", UEFI / "qemu/run.py")
select_dtb = module("select_dtb", UEFI / "select-dtb.py")
build = module("build", HERE.parent / "build.py")

# 选择程序的 QEMU 版把 0x0c000000 起的电源芯片寄存器换到这里，见 stage/Hardware.h
WINDOW = 0x60000000
PON, PINS = 1, 81                      # 与真机上的通道号相同
LOG = 0x9FA00000
UP, DOWN, POWER = 1, 2, 4


class Debugger:
    """QEMU 的 gdb 接口，只有用得到的几条命令。"""

    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try:
                self.s.connect(str(path))
                break
            except OSError:
                time.sleep(0.1)
        self.s.settimeout(120)
        self.data = b""

    def _byte(self):
        if not self.data:
            self.data = self.s.recv(65536)
            if not self.data:
                raise SystemExit("QEMU 断开了")
        c, self.data = self.data[:1], self.data[1:]
        return c

    def receive(self, timeout=120):
        self.s.settimeout(timeout)
        while self._byte() != b"$":
            pass
        body = b""
        while (c := self._byte()) != b"#":
            body += c
        self._byte(), self._byte()
        self.s.sendall(b"+")
        return body.decode()

    def send(self, text):
        self.s.sendall(f"${text}#{sum(text.encode()) & 0xFF:02x}".encode())

    def call(self, text):
        self.send(text)
        return self.receive()

    def ok(self, text):
        if (answer := self.call(text)) != "OK":
            raise SystemExit(f"gdb 命令 {text[:20]} 返回 {answer}")

    def cont(self):
        self.send("c")

    def halt(self):
        self.s.sendall(b"\x03")
        self.receive()

    def registers(self):
        raw = bytes.fromhex(self.call("g"))
        return list(struct.unpack_from("<33Q", raw))       # x0–x30、sp、pc

    def write(self, address, data):
        self.ok(f"M{address:x},{len(data):x}:{data.hex()}")

    def set_register(self, number, value):
        self.ok(f"P{number:x}={value.to_bytes(8, 'little').hex()}")


class Test:
    def __init__(self, a):
        self.a, self.out, self.failed = a, a.output.resolve(), 0
        self.out.mkdir(parents=True, exist_ok=True)
        whole, _, android, _ = build.boot_image(a.android)
        self.kernel, _ = build.gunzip(android["kernel"])
        _, _, dual, _ = build.boot_image(a.image)
        self.packed, _ = build.gunzip(dual["kernel"])
        self.ramdisk = dual["ramdisk"]
        self.check("ramdisk 与备份相同", self.ramdisk == android["ramdisk"])
        self.check("设备树与备份相同", dual["dtb"] == android["dtb"])
        self.base = launcher.KERNEL + a.slot * 0x8000
        self.initrd = (0xB0000000 - 0x1000 - len(self.ramdisk)) & ~0xFFF
        self.at = self.initrd - 0x201000
        tree = self.out / "tree.dtb"
        tree.write_bytes(a.tree.read_bytes() if a.tree else select_dtb.select(a.android.read_bytes()))
        for name, value in (("linux,initrd-start", self.initrd), ("linux,initrd-end", self.initrd + len(self.ramdisk))):
            subprocess.run(["fdtput", "-t", "x", tree, "/chosen", name, hex(value >> 32), hex(value & 0xFFFFFFFF)], check=True)
        self.tree = tree.read_bytes()

    def check(self, what, good, detail=""):
        self.failed += not good
        print(f"  {'通过' if good else '失败'}  {what}" + (f"：{detail}" if detail and not good else ""), flush=True)

    def start(self):
        out = self.out
        (out / "kernel.bin").write_bytes(self.packed)
        (out / "ramdisk.bin").write_bytes(self.ramdisk)
        subprocess.run(["clang", "--target=aarch64-none-elf", "-march=armv8.2-a", "-nostdlib", "-fuse-ld=lld", "-Wl,-Ttext=0x40100000", "-Wl,-e,_start",
                        f"-DKERNEL={self.base:#x}", *(["-DUFS"] if self.a.disk else []), f"-DDEVICE_TREE={self.at:#x}", UEFI / "qemu/abl.S", "-o", out / "abl.elf"], check=True)
        for name in ("qmp.sock", "gdb.sock"):
            (out / name).unlink(missing_ok=True)
        load = lambda f, address: ["-device", f"loader,file={out / f},addr={address:#x},force-raw=on"]
        disk = ["-device", "ufs,id=ufs0,serial=test,addr=5", "-drive", f"if=none,id=lu0,file={self.a.disk},format=raw", "-device", "ufs-lu,bus=ufs0,drive=lu0,lun=0"] if self.a.disk else []
        self.qemu = subprocess.Popen(["qemu-system-aarch64", "-M", "virt,gic-version=3,virtualization=on", "-cpu", "cortex-a76,cntfrq=19200000", "-smp", "8", "-m", "9G", "-S",
                                      "-nic", "none", "-display", "none", "-serial", "none", "-monitor", "none", "-no-reboot", "-no-shutdown",
                                      "-qmp", f"unix:{out / 'qmp.sock'},server=on,wait=off", "-gdb", f"unix:{out / 'gdb.sock'},server=on,wait=off",
                                      *load("kernel.bin", self.base), *load("tree.dtb", self.at), *load("ramdisk.bin", self.initrd),
                                      "-device", f"loader,file={out / 'abl.elf'},cpu-num=0", *disk])
        self.monitor = launcher.Monitor(out / "qmp.sock")
        self.gdb = Debugger(out / "gdb.sock")
        self.gdb.call("qSupported:xmlRegisters=aarch64")
        self.gdb.ok(f"Z1,{self.base:x},4")
        self.gdb.cont()
        self.gdb.receive()
        now = self.gdb.registers()
        self.check("引导器跳到镜像开头", now[32] == self.base and now[0] == self.at, f"pc {now[32]:#x} x0 {now[0]:#x}")
        # 除了 x0 都换成容易辨认的值，离开选择程序时应当还是它们
        self.given = [self.at, 0xA0000000, self.base - 0xA0000000, 0, *(0x1111_0000_0000_0000 + n for n in range(4, 31))]
        for n, value in enumerate(self.given):
            self.gdb.set_register(n, value)

    def leave_start(self):
        """走过断点所在的第一条指令再继续。直接继续的话，QEMU 会原地再停一次，看上去像是已经从选择程序回来。"""
        self.gdb.ok(f"z1,{self.base:x},4")
        self.gdb.call("s")
        now = self.gdb.registers()[32]
        self.check("第一条指令跳进选择程序", now == self.base + len(self.kernel) + -len(self.kernel) % 4096, hex(now))
        self.gdb.ok(f"Z1,{self.base:x},4")
        self.gdb.cont()

    def memory(self, address, size):
        path = self.out / "memory.raw"
        path.unlink(missing_ok=True)
        self.monitor.call("pmemsave", val=address, size=size, filename=str(path))
        data = path.read_bytes()
        path.unlink()
        return data

    def log(self):
        head = self.memory(LOG, 0x2000)
        signature, _, size = struct.unpack_from("<III", head)
        return head[12:12 + size].decode(errors="replace") if signature == 0x43474244 else ""

    def screenshot(self, name):
        launcher.write_png(self.out / f"{name}.png", self.memory(launcher.SCREEN, launcher.WIDTH * launcher.HEIGHT * 4), 4)

    def keys(self, pressed):
        """设定按键状态。写内存时处理器要停着。"""
        g = self.gdb
        g.halt()
        self.set_keys(pressed)
        g.cont()

    def set_keys(self, pressed):
        window = lambda address: WINDOW + address - 0x0C000000
        self.gdb.write(window(0x0E600000 + 0x80 * PON + 0x18), struct.pack("<I", (pressed & POWER) // POWER | (pressed & DOWN)))
        self.gdb.write(window(0x0E600000 + 0x80 * PINS + 0x18), struct.pack("<I", 0 if pressed & UP else 1))

    def power_chip(self):
        """准备仲裁器的版本、通道表和“已完成”状态。"""
        window = lambda address: WINDOW + address - 0x0C000000
        self.gdb.write(window(0x0C440000), struct.pack("<I", 0x50010000))
        for channel, owner in ((PON, 0x008), (PINS, 0x4C2)):
            self.gdb.write(window(0x0C440900 + 4 * channel), struct.pack("<I", owner << 8))
            self.gdb.write(window(0x0E600000 + 0x80 * channel + 0x08), struct.pack("<I", 1))
        self.set_keys(0)

    def press(self, key):
        self.keys(key)
        time.sleep(0.3)
        self.keys(0)
        time.sleep(0.3)

    def arrived(self, seconds):
        """等到第二次停在安卓内核的开头，然后逐项比较。"""
        try:
            self.gdb.receive(seconds)
        except TimeoutError:
            self.check("到达安卓内核的第一条指令", False, "超时")
            print(self.log())
            return False
        now = self.gdb.registers()
        self.check("到达安卓内核的第一条指令", now[32] == self.base, f"pc {now[32]:#x}")
        self.check("选择程序的日志以跳转结束", self.log().rstrip().endswith(f"jump to {self.base:x}") or "starting Android" in self.log().splitlines()[-1])
        # x16、x17 是调用约定里的临时寄存器，选择程序用它们跳转
        wrong = [f"x{n}={now[n]:#x}" for n in range(31) if n not in (16, 17) and now[n] != self.given[n]]
        self.check("x0–x30 与交接时相同（x16、x17 除外）", not wrong, " ".join(wrong))
        text = self.monitor.call("human-monitor-command", **{"command-line": "info registers"})["return"]
        state = int(re.search(r"PSTATE=([0-9a-f]+)", text)[1], 16)
        self.check("EL1，中断全部屏蔽", state & 0x3CF == 0x3C5, hex(state))
        kernel = self.memory(self.base, len(self.kernel))
        wrong = [i for i in range(0, len(kernel), 4) if kernel[i:i + 4] != self.kernel[i:i + 4]] if kernel != self.kernel else []
        self.check(f"安卓内核 {len(self.kernel)} 字节与备份逐字节相同", not wrong,
                   f"{len(wrong)} 处不同，" + "，".join(f"{i:#x}: {self.kernel[i:i + 4].hex()} -> {kernel[i:i + 4].hex()}" for i in wrong[:8]))
        self.check("ramdisk 逐字节相同", self.memory(self.initrd, len(self.ramdisk)) == self.ramdisk)
        self.check("设备树逐字节相同", self.memory(self.at, len(self.tree)) == self.tree)
        return True

    def linux(self, seconds):
        """继续运行，看内核有没有写出版本信息。它没有 QEMU 的设备的驱动，不会启动到底。"""
        banner = re.search(rb"Linux version 4\.19[^\0]{20,200}", self.kernel)[0].split(b"\n")[0][:60]
        self.gdb.ok(f"z1,{self.base:x},4")
        self.gdb.cont()
        time.sleep(seconds)
        self.gdb.halt()
        memory = self.memory(self.base, struct.unpack_from("<Q", self.kernel, 16)[0])
        # 内核文件里本来就有一份；运行后日志缓冲区里多出一份
        places = [m.start() for m in re.finditer(re.escape(banner), memory)]
        grown = len(places) > self.kernel.count(banner)
        self.check("安卓内核开始运行，日志里有版本信息", grown, f"找到 {len(places)} 处")
        if grown:
            # 日志缓冲区里每条记录前面有二进制的头部，只留下可以显示的文字
            log = memory[places[-1]:places[-1] + 0x40000]
            text = [m[0].decode() for m in re.finditer(rb"[\x20-\x7e]{6,}", log)]
            (self.out / "linux.txt").write_text("\n".join(text) + "\n")
            print(f"  安卓内核的日志 -> {self.out / 'linux.txt'}")
        now = self.gdb.registers()
        print(f"  {seconds} 秒后 pc {now[32]:#x}")

    def finish(self):
        self.monitor.call("quit")
        self.qemu.wait(10)
        print("全部通过" if not self.failed else f"{self.failed} 项失败")
        sys.exit(self.failed != 0)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("image", type=Path)
    p.add_argument("android", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("scene", choices=("timeout", "keys", "recovery", "fault", "record", "direct"))
    p.add_argument("--tree", type=Path)
    p.add_argument("--slot", type=int, default=0)
    p.add_argument("--disk", type=Path)
    p.add_argument("--linux", type=int, default=0, help="到达安卓内核后再运行这么多秒")
    a = p.parse_args()
    t = Test(a)
    before = a.disk.read_bytes() if a.disk else b""
    try:
        t.start()
        if a.scene == "direct":
            t.linux(a.linux)
            return t.finish()
        if a.scene != "timeout":
            t.power_chip()
        t.leave_start()
        time.sleep(1.5)
        t.screenshot("menu")
        if a.scene in ("keys", "record"):
            t.press(DOWN)
            t.screenshot("moved")
            t.press(POWER)
        elif a.scene == "recovery":
            for _ in range(2 if "default 2" in t.log() else 1):
                t.press(DOWN)
            t.press(POWER)
            time.sleep(3)
            t.screenshot("refused")
        elif a.scene == "fault":
            t.gdb.halt()
            t.gdb.set_register(32, 0x4)          # 那里不是程序
            t.gdb.cont()
        if t.arrived(90) and a.linux:
            t.linux(a.linux)
        print("".join("    " + line + "\n" for line in t.log().splitlines()), end="")
        if a.disk:
            after = a.disk.read_bytes()
            changed = [i for i in range(0, len(after), 4096) if after[i:i + 4096] != before[i:i + 4096]]
            wanted = a.scene == "record"
            t.check("磁盘上只改动了一块" if wanted else "磁盘没有被改动", len(changed) == wanted, str([c // 4096 for c in changed]))
            if changed:
                block = after[changed[0]:changed[0] + 24]
                t.check("记录的内容是安卓", struct.unpack_from("<4I", block, 8) == (1, changed[0] // 4096, 1, 0xFFFFFFFE) and block[:8] == b"GTS7DUAL")
    finally:
        if t.qemu.poll() is None and sys.exc_info()[0]:
            t.qemu.kill()
    t.finish()


if __name__ == "__main__":
    main()
