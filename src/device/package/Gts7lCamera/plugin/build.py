#!/usr/bin/env python3
"""编译相机插件（iPadOS 的动态库），不需要苹果的开发包，也不需要 Mac。

  build.py 输出目录      得到 H13ISP.mediacapture、AVCaptureSession.plist 和 camera.trustcache

系统函数的声明在 Apple.h，链接用的符号表（.tbd）由下面的 LIBRARIES 生成。系统拒绝没有签名的程序，所以最后加上临时签名：
只有每一页的摘要，没有证书；内核按摘要的摘要（CDHash）认可它，名单由引导程序交给内核（src/uefi/build.sh）。
"""
import hashlib
import importlib.util
import re
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
NAME = 'H13ISP.mediacapture'                                   # CMCapture 里写死的文件名
INSTALL = f'/System/Library/MediaCapture/{NAME}'
TARGET = 'arm64-apple-ios17.0'
SOURCES = ('Device', 'Stream', 'Values', 'Link', 'Develop', 'Exposure')
PAGE = 16384                                                   # 与内核的页大小一致
FRAMEWORKS = '/System/Library/Frameworks'
LIBRARIES = {
    f'{FRAMEWORKS}/CoreFoundation.framework/CoreFoundation': r'CF\w+|kCF\w+|__CFConstantStringClassReference',
    f'{FRAMEWORKS}/CoreGraphics.framework/CoreGraphics': r'CGRect\w+',
    f'{FRAMEWORKS}/CoreMedia.framework/CoreMedia': r'CM\w+',
    f'{FRAMEWORKS}/CoreVideo.framework/CoreVideo': r'CV\w+|kCV\w+',
    f'{FRAMEWORKS}/IOKit.framework/Versions/A/IOKit': r'IO\w+',
    '/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture': r'FigCapture\w+',
    '/usr/lib/libSystem.B.dylib': r'pthread_\w+|malloc|calloc|free|memcpy|memset|bzero|snprintf|vsnprintf|mach_\w+|_\w*chk\w*|_\w+_chk',
}


def run(*command):
    return subprocess.run([str(c) for c in command], check=True, capture_output=True, text=True).stdout


def undefined(objects):
    """目标文件里要由系统提供的符号，去掉开头的下划线。"""
    own, wanted = set(), set()
    for line in run('llvm-nm', '-g', *objects).splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[-1].startswith('_'):
            (wanted if parts[-2] == 'U' else own).add(parts[-1][1:])
    return wanted - own


def stubs(symbols, out):
    """每个系统库写一份只含用到的符号的描述。有符号归不到任何库时停止。"""
    files = []
    for path, pattern in LIBRARIES.items():
        mine = sorted(s for s in symbols if re.fullmatch(pattern, s))
        symbols = symbols - set(mine)
        if not mine:
            continue
        file = out / f'{Path(path).name}.tbd'
        file.write_text('--- !tapi-tbd\ntbd-version: 4\ntargets: [ arm64-ios ]\n' f'install-name: {path}\n'
                        'exports:\n  - targets: [ arm64-ios ]\n    symbols: [ ' + ', '.join(f"'_{s}'" for s in mine) + ' ]\n...\n')
        files.append(file)
    if symbols:
        sys.exit(f'不知道这些符号在哪个系统库里：{sorted(symbols)}')
    return files


def commands(data):
    at = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        command, size = struct.unpack_from('<2I', data, at)
        yield command, at, size
        at += size


def sign(data, identifier):
    """加上临时签名，返回 (文件内容, CDHash)。签名放在 __LINKEDIT 的末尾，由新加的 LC_CODE_SIGNATURE 指出位置。"""
    data = bytearray(data)
    count, total = struct.unpack_from('<2I', data, 16)
    segments = {bytes(data[at + 8:at + 24]).rstrip(b'\0'): at for command, at, _ in commands(data) if command == 0x19}
    if any(command == 0x1d for command, _, _ in commands(data)):
        sys.exit('已经有签名')
    first = min(struct.unpack_from('<I', data, at + 72 + 80 * i + 48)[0] for name, at in segments.items() if name == b'__TEXT'
                for i in range(struct.unpack_from('<I', data, at + 64)[0]))
    end = 32 + total
    if end + 16 > first or any(data[end:end + 16]):
        sys.exit('文件头没有位置放签名的说明')
    data += bytes(-len(data) % 16)
    limit = len(data)
    pages = -(-limit // PAGE)
    name = identifier.encode() + b'\0'
    # CodeDirectory 第 0x20400 版：头 88 字节，名字，然后每页一个 SHA-256
    hashes = 88 + len(name)
    length = hashes + 32 * pages
    blob = 12 + 8 + length                                     # SuperBlob 的头、一项索引、CodeDirectory
    size = blob + -blob % 16
    struct.pack_into('<4I', data, end, 0x1d, 16, limit, size)
    struct.pack_into('<2I', data, 16, count + 1, total + 16)
    link = segments[b'__LINKEDIT']
    start, _ = struct.unpack_from('<2Q', data, link + 40)
    struct.pack_into('<Q', data, link + 48, limit + size - start)
    memory = limit + size - start
    struct.pack_into('<Q', data, link + 32, memory + -memory % PAGE)
    text = segments[b'__TEXT']
    text_offset, text_size = struct.unpack_from('<2Q', data, text + 40)
    directory = struct.pack('>9I4BI', 0xfade0c02, length, 0x20400, 2, hashes, 88, 0, pages, limit, 32, 2, 0, PAGE.bit_length() - 1, 0)
    directory += struct.pack('>IIIQQQQ', 0, 0, 0, 0, text_offset, text_size, 0)   # scatter、team、spare3、64 位长度、可执行段
    assert len(directory) == 88
    directory += name + b''.join(hashlib.sha256(data[i * PAGE:min((i + 1) * PAGE, limit)]).digest() for i in range(pages))
    signature = struct.pack('>3I2I', 0xfade0cc0, blob, 1, 0, 20) + directory
    return bytes(data) + signature + bytes(size - blob), hashlib.sha256(directory).digest()[:20]


def trust_list(hashes):
    """第 2 版信任列表，格式同 src/metal/trust.py。"""
    entries = b''.join(h + bytes([2, 0, 0, 0]) for h in sorted(set(hashes)))
    return struct.pack('<I16sI', 2, hashlib.sha256(entries).digest()[:16], len(entries) // 24) + entries


def build(out):
    out.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location('camera_profile', HERE / 'profile.py')
    profile = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(profile)
    header = (HERE / 'Stream.h').read_text(encoding='utf-8')
    if [int(re.search(rf'{key} = (\d+)', header)[1]) for key in ('NATIVE_WIDTH', 'NATIVE_HEIGHT', 'NATIVE_RATE')] != [profile.WIDTH, profile.HEIGHT, profile.RATE]:
        sys.exit('Stream.h 与 profile.py 的画面大小不同')
    objects = []
    for name in SOURCES:
        objects.append(out / f'{name}.o')
        subprocess.run(['clang', '-target', TARGET, '-std=gnu11', '-O2', '-fblocks', '-ffreestanding', '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror',
                        '-Wno-four-char-constants', '-Wno-multichar', '-c', HERE / f'{name}.c', '-o', objects[-1]], check=True)
    linker = next(path for path in ('ld64.lld', 'ld64.lld-21') if subprocess.run(['which', path], capture_output=True).returncode == 0)
    plain = out / 'plain.dylib'
    subprocess.run([linker, '-dylib', '-arch', 'arm64', '-platform_version', 'ios', '17.0', '17.0', '-headerpad', '0x100', '-dead_strip', '-install_name', INSTALL,
                    '-o', plain, *objects, *stubs(undefined(objects), out)], check=True)
    data, cdhash = sign(plain.read_bytes(), 'org.t870.camera')
    (out / NAME).write_bytes(data)
    (out / 'AVCaptureSession.plist').write_bytes(profile.profile())
    (out / 'camera.trustcache').write_bytes(trust_list([cdhash]))
    print(f'{NAME}：{len(data)} 字节，CDHash {cdhash.hex()}')
    return out / NAME, out / 'AVCaptureSession.plist'


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    build(Path(sys.argv[1]))
