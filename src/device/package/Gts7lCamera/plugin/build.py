#!/usr/bin/env python3
"""编译相机插件（iPadOS 的动态库），不需要苹果的开发包，也不需要 Mac。

  build.py 输出目录      得到 H13ISP.mediacapture、测试程序、AVCaptureSession.plist 和 camera.trustcache

系统函数的声明在 Apple.h，链接用的符号表（.tbd）由下面的 LIBRARIES 生成。系统拒绝没有签名的程序，所以最后加上临时签名（sign.py），
内核认可的名单由引导程序交给它（src/uefi/build.sh）。
"""
import importlib.util
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE))
from sign import commands, sign, trust_list  # noqa: E402

NAME = 'H13ISP.mediacapture'                                   # CMCapture 里写死的文件名
INSTALL = f'/System/Library/MediaCapture/{NAME}'
TARGET = 'arm64-apple-ios17.0'
SOURCES = ('Device', 'Stream', 'Values', 'Link', 'Develop', 'Exposure', 'Watch', 'Metal', 'Encoder', 'Codecs', 'Photo', 'Jpeg', 'Movie', 'Notify', 'Flow', '../Turns')
CHAINED_FIXUPS = 0x80000034                                    # LC_DYLD_CHAINED_FIXUPS
CHECK = 'sleepd'                                               # 测试程序代替的后台程序，见 check/Check.c
# 沙盒与系统自带的「相机」相同（MobileSlideShow），否则后台程序默认的沙盒不允许它找相机服务
CHECK_ENTITLEMENTS = {'platform-application': True, 'com.apple.private.avfoundation.background-camera-access': True,
                      'com.apple.private.tcc.allow': ['kTCCServiceCamera'], 'com.apple.private.security.no-container': True,
                      'seatbelt-profiles': ['MobileSlideShow'],
                      'com.apple.developer.avfoundation.multitasking-camera-access': True}
FRAMEWORKS = '/System/Library/Frameworks'
LIBRARIES = {
    f'{FRAMEWORKS}/CoreFoundation.framework/CoreFoundation': r'CF\w+|kCF\w+|__CFConstantStringClassReference',
    f'{FRAMEWORKS}/CoreGraphics.framework/CoreGraphics': r'CGRect\w+',
    f'{FRAMEWORKS}/CoreMedia.framework/CoreMedia': r'CM\w+',
    f'{FRAMEWORKS}/CoreVideo.framework/CoreVideo': r'CV\w+|kCV\w+',
    f'{FRAMEWORKS}/VideoToolbox.framework/VideoToolbox': r'VT\w+',
    f'{FRAMEWORKS}/IOSurface.framework/IOSurface': r'IOSurface\w+',      # 要排在 IOKit 前面
    f'{FRAMEWORKS}/IOKit.framework/Versions/A/IOKit': r'IO\w+',
    '/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture': r'FigCapture\w+',
    '/usr/lib/libMobileGestalt.dylib': r'MG\w+',
    '/usr/lib/libobjc.A.dylib': r'objc_\w+|sel_\w+|class_\w+|method_\w+',
    '/usr/lib/libSystem.B.dylib': r'pthread_\w+|dispatch_\w+|dlopen|dlsym|dladdr|getpid|getprogname|sleep|malloc|calloc|free|memcpy|memset|bzero|snprintf|vsnprintf|mach_\w+|os_log_\w+|_NSConcrete\w+|_\w*chk\w*|_\w+_chk',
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
    out.mkdir(exist_ok=True)
    for path, pattern in LIBRARIES.items():
        mine = sorted(s for s in symbols if re.fullmatch(pattern, s))
        symbols = symbols - set(mine)
        if not mine:
            continue
        file = out / f'{Path(path).name}.tbd'
        file.write_text('--- !tapi-tbd\ntbd-version: 4\ntargets: [ arm64-ios ]\n' f'install-name: {path}\n'
                        'exports:\n  - targets: [ arm64-ios ]\n    symbols: [ ' + ', '.join(f"'_{s}'" for s in mine) + ' ]\n...\n', newline='\n')
        files.append(file)
    if symbols:
        sys.exit(f'不知道这些符号在哪个系统库里：{sorted(symbols)}')
    return files


def link(sources, out, target, identifier, options, entitlements=None):
    """编译、链接并签名，返回 CDHash。"""
    objects = []
    for source in sources:
        objects.append(out / f'{identifier}.{Path(source).stem}.o')
        subprocess.run(['clang', '-target', TARGET, '-std=gnu11', '-O2', '-fblocks', '-ffreestanding', '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror',
                        '-Wno-four-char-constants', '-Wno-multichar', '-c', HERE / source, '-o', objects[-1]], check=True)
    linker = next(path for path in ('ld64.lld', 'ld64.lld-21') if subprocess.run(['which', path], capture_output=True).returncode == 0)
    plain = out / f'{identifier}.plain'
    libraries = stubs(undefined(objects), out / f'{identifier}.stubs')
    subprocess.run([linker, '-arch', 'arm64', '-platform_version', 'ios', '17.0', '17.0', '-headerpad', '0x100', '-dead_strip', '-fixup_chains', *options,
                    '-o', plain, *objects, *libraries], check=True)
    linked = plain.read_bytes()
    # 不同版本的 lld 默认值不同。用旧的方式绑定符号时，还要系统提供 dyld_stub_binder，而上面的符号表里没有它
    if CHAINED_FIXUPS not in [command for command, _, _ in commands(linked)] or b'dyld_stub_binder' in linked:
        sys.exit(f'{target.name} 没有使用 chained fixups，请检查 {linker} 的版本')
    data, cdhash = sign(linked, identifier, entitlements)
    target.write_bytes(data)
    print(f'{target.name}：{len(data)} 字节，CDHash {cdhash.hex()}')
    return cdhash


def build(out):
    out.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location('camera_profile', HERE / 'profile.py')
    profile = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(profile)
    header = (HERE / 'Stream.h').read_text(encoding='utf-8')
    if [int(re.search(rf'{key} = (\d+)', header)[1]) for key in ('NATIVE_WIDTH', 'NATIVE_HEIGHT', 'NATIVE_RATE')] != [profile.WIDTH, profile.HEIGHT, profile.RATE]:
        sys.exit('Stream.h 与 profile.py 的画面大小不同')
    hashes = [link([f'{name}.c' for name in SOURCES], out, out / NAME, 'org.t870.camera', ['-dylib', '-install_name', INSTALL]),
              link(['../check/Check.c', 'Link.c'], out, out / CHECK, 'org.t870.camera-check', ['-e', '_main'], CHECK_ENTITLEMENTS)]
    (out / 'AVCaptureSession.plist').write_bytes(profile.profile())
    (out / 'AVCaptureSession-720p30.plist').write_bytes(profile.profile(profile.SMALL))
    (out / 'camera.trustcache').write_bytes(trust_list(hashes))
    return {'plugin': out / NAME, 'profile': out / 'AVCaptureSession.plist', 'profile720': out / 'AVCaptureSession-720p30.plist',
            'check': out / CHECK}


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    build(Path(sys.argv[1]))
