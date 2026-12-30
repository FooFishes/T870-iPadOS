#!/usr/bin/env python3
"""把安卓和 iPadOS 合成一个 boot 镜像，开机时用菜单选择。在 WSL 里运行，不接触平板。

用法：build.py <安卓 boot 备份.img> <iPadOS 的 boot.img> <输出.img> [选项]
  --default android|ipados   倒计时结束时启动哪个，默认 android
  --timeout 秒               菜单等待的时间，默认 5
  --remember 0|1|2           0 不访问闪存（默认）；1 读取上次的选择；2 另外保存新的选择
  --qemu                     选择程序编译成 QEMU 测试版，这样的镜像不能上机

iPadOS 的 boot.img 由 src/uefi/build.sh 生成。环境变量 UEFI 是 Mu-Silicium 目录（默认在 WORK 里，WORK 默认 ~/unixnu），从中取屏幕字体。
输出不能是任何一个输入。先在内存里做好并核对，再换掉原来的输出；失败时原来的文件不变。
途中断电时，镜像旁边也不会留下另一次构建的 ELF；但在 Windows 上运行，或者输出所在的文件系统不能同步目录时，不保证这一点。
输出和 boot 分区一样大（68 MiB），含有三星、苹果的程序，不得提交。做好后用 verify.py 检查。

镜像里的内核 = 安卓内核（只改第一条指令）+ 选择程序 + BootShim 和 UEFI + iPadOS 的 payload，整个用 gzip 压缩。
ramdisk、设备树、内核命令行和镜像末尾的签名数据都是安卓原来的，所以引导器为安卓准备的内容不变。
"""
import argparse
import errno
import os
import re
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
PAGE = 4096
PARTITION = 71303168                  # boot 分区的大小
CHOICES = {"android": 1, "ipados": 2}
SOURCES = ["stage/Entry.S", "stage/Stage.c", "stage/Menu.c", "stage/Record.c", "stage/Keys.c", "stage/Screen.c", "stage/Storage.c",
           "stage/Log.c", "stage/Copy.c", "stage/Hardware.c", "../device/package/Gts7lUfs/UfsCore.c",
           "../uefi/Platforms/Samsung/gts7lwifiPkg/Library/PlatformSecLib/ResetMark.c"]
FLAGS = ["--target=aarch64-none-elf", "-march=armv8-a", "-Os", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fPIE",
         # 缓存和 MMU 关闭时不能有不对齐的访问；表格里不能有地址，因为没有加载器来重定位
         "-mstrict-align", "-mgeneral-regs-only", "-fdirect-access-external-data", "-fno-jump-tables", "-fno-builtin",
         "-fno-stack-protector", "-fno-asynchronous-unwind-tables", "-ffunction-sections", "-fdata-sections"]
up = lambda n, size=PAGE: -(-n // size) * size


def boot_image(path):
    """拆开 Android boot 镜像。返回头部字段和各段内容。"""
    b = path.read_bytes()
    if b[:8] != b"ANDROID!":
        sys.exit(f"{path} 不是 boot 镜像")
    kernel, _, ramdisk, _, second, _, _, page, version = struct.unpack_from("<9I", b, 8)
    if page != PAGE or second or version not in (1, 2):
        sys.exit(f"{path} 的格式不支持：每页 {page}，版本 {version}")
    recovery_dtbo = struct.unpack_from("<I", b, 1632)[0]
    dtb = struct.unpack_from("<I", b, 1648)[0] if version == 2 else 0
    parts, at = {}, PAGE
    for name, size in (("kernel", kernel), ("ramdisk", ramdisk), ("recovery_dtbo", recovery_dtbo), ("dtb", dtb)):
        if at + size > len(b):
            sys.exit(f"{path} 不完整")
        parts[name] = b[at:at + size]
        at += up(size)
    return b, version, parts, at


def gunzip(blob):
    """返回解压后的内容和后面剩下的字节。没有压缩时原样返回。"""
    if blob[:2] != b"\x1f\x8b":
        return blob, b""
    d = zlib.decompressobj(31)
    try:
        data = d.decompress(blob)
    except zlib.error as error:
        sys.exit(f"gzip 数据损坏：{error}")
    if not d.eof:                        # 少了结尾时 zlib 不报错，照样给出前面的内容
        sys.exit("gzip 数据不完整")
    return data, d.unused_data


def separate(*paths):
    """这些路径要各不相同。换个写法、符号链接和硬链接指向同一个文件也不行。"""
    for i, one in enumerate(paths):
        for two in paths[i + 1:]:
            if one.resolve() == two.resolve() or one.exists() and two.exists() and one.samefile(two):
                sys.exit(f"{one} 和 {two} 是同一个文件")


def sync_folder(folder):
    """等目录里的改名和删除写进磁盘，不然断电后留下的可能是后一步、没有前一步。

    Windows 不能打开目录，有的文件系统不能同步目录。这时跳过，断电后留下哪几步没有保证。
    """
    if not hasattr(os, "O_DIRECTORY"):
        return
    handle = os.open(folder, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(handle)
    except OSError as error:
        if error.errno != errno.EINVAL:
            raise
    finally:
        os.close(handle)


def publish(files):
    """换上镜像和它的附属文件（第二个起）：要么全部换成这次的，要么都和原来一样。

    先写好新的、另存旧的，都在旁边新建文件，写进磁盘并读回核对。换的时候先拿走旧的附属文件，再换镜像，最后放新的附属文件，
    每一步写进磁盘以后才做下一步，所以就算在这中间断电，镜像旁边也不会是另一次构建的附属文件。
    目录不能同步时（见 sync_folder）只在断电这一点上没有保证，那以后要用 verify.py --elf 核对。
    """
    made, targets = [], [path.resolve() for path, _ in files]

    def create(target, kind, data):
        path = target.with_name(f"{target.name}.{kind}{os.getpid()}")
        with open(path, "xb") as f:      # 已经有这个文件时在这里报错，不覆盖也不清理它
            made.append(path)
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        if path.read_bytes() != data:
            sys.exit(f"{path} 写入后读回不一致")
        return path

    def swap(sources, sync):             # 没有对应的来源时，那个文件本来就不存在
        for target in targets[1:]:
            target.unlink(missing_ok=True)
            sync(target.parent)
        for source, target in zip(sources, targets):
            if source:
                os.replace(source, target)
            else:
                target.unlink(missing_ok=True)
            sync(target.parent)

    def try_sync(folder):
        try:
            sync_folder(folder)
        except OSError:
            pass

    try:
        new = [create(target, "part", data) for target, (_, data) in zip(targets, files)]
        old = [create(target, "old", target.read_bytes()) if target.exists() else None for target in targets]
        try:
            swap(new, sync_folder)
        except BaseException:
            made[:] = new                # 旧的那份放回去之前不能清理
            swap(old, try_sync)          # 出错的可能正是同步，不能因此放不回去
            raise
    finally:
        for path in made:
            path.unlink(missing_ok=True)


def font_header(uefi):
    """从 EDK2 的 LaffStd.c（BSD-2-Clause-Patent）取出 ASCII 字形。"""
    source = Path(uefi) / "Mu_Basecore/MdeModulePkg/Universal/Console/GraphicsConsoleDxe/LaffStd.c"
    glyphs = {int(m[1], 16): m[2] for m in re.finditer(r"\{\s*0x([0-9a-fA-F]{4}),\s*0x00,\s*\{([^}]*)\}", source.read_text())}
    rows = [glyphs.get(c) for c in range(0x20, 0x7F)]
    if any(r is None or r.count(",") != 18 for r in rows):
        sys.exit("字体文件的格式不对")
    return ("enum { FONT_WIDTH = 8, FONT_HEIGHT = 19, FONT_FIRST = 0x20, FONT_LAST = 0x7e };\n"
            "static const uint8_t font[][FONT_HEIGHT] = {\n" + "".join(f"  {{{r}}},\n" for r in rows) + "};\n")


def compile_stage(uefi, qemu):
    """编译选择程序，返回按基址 0 排好的内容，和带符号的 ELF 文件。"""
    package = HERE.parent / "uefi/Platforms/Samsung/gts7lwifiPkg/Include"
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        (work / "Font.h").write_text(font_header(uefi))
        objects = []
        for source in SOURCES:
            objects.append(work / (Path(source).stem + ".o"))
            subprocess.run(["clang", *FLAGS, *(["-DQEMU_TEST"] if qemu else []), f"-I{work}", f"-I{HERE / 'stage/shim'}", f"-I{package}", "-c", HERE / source, "-o", objects[-1]], check=True)
        elf = work / "stage.elf"
        subprocess.run(["ld.lld", "-pie", "--no-dynamic-linker", "-z", "norelro", "--gc-sections", "--fatal-warnings", "-T", HERE / "stage/stage.ld", *objects, "-o", elf], check=True)
        if "R_AARCH64" in subprocess.run(["llvm-readobj", "-r", elf], check=True, capture_output=True, text=True).stdout:
            sys.exit("选择程序里有需要重定位的地址")
        if " U " in subprocess.run(["llvm-nm", elf], check=True, capture_output=True, text=True).stdout:
            sys.exit("选择程序里有没有定义的符号")
        subprocess.run(["llvm-objcopy", "-O", "binary", "--only-section=.stage", elf, work / "stage.bin"], check=True)
        return (work / "stage.bin").read_bytes(), elf.read_bytes()


def combine(android, stage, firmware, payload, choice, timeout, remember):
    """把各部分接在安卓内核后面。选择程序和 payload 落在安卓内核的 .bss 范围里，安卓启动时自己会清零。"""
    if android[0x38:0x3C] != b"ARMd" or up(len(stage)) != len(stage):
        sys.exit("安卓内核不是 arm64 的 Image")
    at = up(len(android))
    firmware_at = at + len(stage)
    payload_at = firmware_at + up(len(firmware))
    total = up(payload_at + len(payload))
    original = struct.unpack_from("<I", android)[0]
    patched = 0x14000000 | at // 4                             # b <选择程序>
    if at // 4 >= 1 << 25 or stage[8:16] != b"GTS7DUAL":
        sys.exit("选择程序的位置不对")
    info = struct.pack("<8s12I", b"GTS7DUAL", 1, at, original, patched, len(android), firmware_at, len(firmware), payload_at, len(payload),
                       choice, timeout, remember)
    out = bytearray(total)
    out[:len(android)] = android
    struct.pack_into("<I", out, 0, patched)
    out[at:at + len(stage)] = stage
    out[at + 8:at + 8 + len(info)] = info
    size = struct.unpack_from("<Q", android, 16)[0]
    struct.pack_into("<I", out, at + 8 + len(info) + 4, size)      # 中间那一项是 QEMU 测试版的标记，编译时已写好
    out[firmware_at:firmware_at + len(firmware)] = firmware
    out[payload_at:payload_at + len(payload)] = payload
    # 引导器按内核头部的大小检查空间。超出安卓原来的大小时才改它
    if total > size:
        struct.pack_into("<Q", out, 16, total)
    return bytes(out)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("android", type=Path)
    p.add_argument("ipados", type=Path)
    p.add_argument("output", type=Path)
    p.add_argument("--default", choices=CHOICES, default="android")
    p.add_argument("--timeout", type=float, default=5)
    p.add_argument("--remember", type=int, choices=(0, 1, 2), default=0)
    p.add_argument("--qemu", action="store_true")
    p.add_argument("--elf", type=Path, help="另存带符号的选择程序，调试用")
    a = p.parse_args()
    if not 1 <= a.timeout <= 60:
        sys.exit("等待时间要在 1 到 60 秒之间")
    separate(a.android, a.ipados, a.output, *([a.elf] if a.elf else []))

    whole, version, android, end = boot_image(a.android)
    if version != 2 or len(whole) != PARTITION or whole[-64:-60] != b"AVBf":
        sys.exit("安卓镜像应当是整个 boot 分区的备份（版本 2，末尾有 AVB 数据）")
    _, _, ipados, _ = boot_image(a.ipados)
    firmware, _ = gunzip(ipados["kernel"])
    payload = ipados["ramdisk"]
    if firmware[0x38:0x3C] != b"ARMd" or payload[:8] != b"UNXNFAT1":
        sys.exit("iPadOS 镜像里没有 BootShim 和 payload")

    kernel, _ = gunzip(android["kernel"])
    work = Path(os.environ.get("WORK") or Path.home() / "unixnu")
    stage, elf = compile_stage(os.environ.get("UEFI") or work / "Mu-Silicium", a.qemu)
    image = combine(kernel, stage, firmware, payload, CHOICES[a.default], int(a.timeout * 1000), a.remember)
    squeeze = zlib.compressobj(9, zlib.DEFLATED, 31)
    packed = squeeze.compress(image) + squeeze.flush()
    if gunzip(packed) != (image, b""):
        sys.exit("压缩后解不出原来的内容")

    header = bytearray(whole[:PAGE])
    struct.pack_into("<I", header, 8, len(packed))
    out = bytearray(header)
    for part in (packed, android["ramdisk"], android["recovery_dtbo"], android["dtb"]):
        out += part.ljust(up(len(part)), b"\0")
    out += whole[end:end + 16].ljust(PAGE, b"\0")           # SEANDROIDENFORCE
    # 末尾的 AVB 数据留在原来的位置。引导器已经解锁，不要求它与内容一致，但一直是在它存在的情况下启动的
    vbmeta = struct.unpack_from(">Q", whole, PARTITION - 64 + 20)[0]
    if len(out) > vbmeta or whole[vbmeta:vbmeta + 4] != b"AVB0":
        sys.exit(f"镜像太大：{len(out)} 字节，最多 {vbmeta}")
    used = len(out)
    out = out.ljust(vbmeta, b"\0") + whole[vbmeta:]
    publish([(a.output, bytes(out)), *([(a.elf, elf)] if a.elf else [])])
    print(f"安卓内核 {len(kernel)}，选择程序 {len(stage)}，UEFI {len(firmware)}，payload {len(payload)}；解压后 {len(image)}，压缩后 {len(packed)} 字节")
    print(f"{a.output}：用了 {used / 1e6:.1f} MB，上限 {vbmeta / 1e6:.1f} MB；默认 {a.default}，等待 {a.timeout:g} 秒，remember {a.remember}" + ("，QEMU 测试版" if a.qemu else ""))


if __name__ == "__main__":
    main()
