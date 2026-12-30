#!/usr/bin/env python3
"""内核里真正带有什么，以及两份启动镜像是不是出自同一次构建。由 build.sh 和 ../kernel/build.sh 调用。

  manifest.py sources <设备层目录>                     编译内核用到的源码的摘要，不含测试和说明
  manifest.py record <kernel.macho> <源码的摘要>       在内核旁边的 build.txt 里记下它由什么编译
  manifest.py contents <kernel.macho>                  内核里带有的固件和插件：名字、长度、SHA-256
  manifest.py extract <kernel.macho> <名字> <输出>     取出其中一份，内核里没有时写出空文件
  manifest.py check <kernel.macho> <设备层目录> <参数>  按启动参数打开的功能核对内核，缺少时列出并返回非 0
  manifest.py packed <payload.json> <kernel.macho>     载荷里的内核就是这一个
  manifest.py seal                                     给标准输入的清单加上最后一行“构建”
  manifest.py same <镜像> <镜像>                        两份镜像各自与完整的清单相符，内核和固件的源码相同；启动参数可以不同

固件从平板自己的备份里放进内核，缺少时内核照样能编译，驱动要到真机上才停下。所以这里只看编译出来的内核：
每一份都在符号 _gts7l_<功能>_<名字>_start 和 _end 之间。
"""
import hashlib
import json
import re
import struct
import sys
import tomllib
from pathlib import Path

# 参数、从第几级起、需要的内容，级别见 src/device/README.md。协处理器另外看 gts7l-dsp-use
NEEDS = (
    ('gts7l-wifi', 1, 'wifi.amss wifi.m3 wifi.board wifi.regdb'),
    ('gts7l-bluetooth', 1, 'bluetooth.patch bluetooth.settings'),
    ('gts7l-gpu', 5, 'gpu.gmu gpu.sqe gpu.zap gpu.zap_segment'),
    ('gts7l-mic', 2, 'dsp.adsp'),
    ('gts7l-camera', 1, 'camera.plugin camera.profile camera.profile720'),
    ('gts7l-camera', 6, 'camera.sensors'),
)
HOW = {
    'wifi': '准备好 Ath12kWifi 和 t870/firmware/wifi/qca6390 后重新编译内核；不要无线时写 WIRELESS=none',
    'bluetooth': '准备好 t870/firmware/bt 后重新编译内核；不要无线时写 WIRELESS=none',
    'gpu': '准备好 t870/firmware/gpu 后重新编译内核',
    'dsp': '用 GTS7L_DSP_FIRMWARE=slpi,adsp,files 重新编译内核',
    'camera': '准备好 t870/firmware/camera 后重新编译内核',
}
# 这几行随启动参数变化，其余的在同一次构建里都相同。UEFI 每次打包都重新编译，链接器写进去的调试信息编号和编译日期会变，
# 所以它的摘要只作记录，源码是否相同看“源码 src/uefi/Platforms”、Mu-Silicium 的版本和补丁
VARIES = ('镜像 ', '内核参数 ', '文件 payload.img ', 'UEFI ', '构建 ')
# 清单里必须各有一行的项目，以及内容应有的样子。少了哪一项，或者写进去的不是真正的摘要，都说不清两份镜像是不是由同样的东西做成
COMMIT, DIGEST = r'[0-9a-f]{40}', r'[0-9a-f]{64}'
REQUIRED = {'镜像': r'\S+ ' + DIGEST, '内核参数': r'\S+( \S+)*', 'UniXNU': COMMIT, 'Mu-Silicium': COMMIT, '构建': DIGEST,
            **dict.fromkeys(('源码 内核', '源码 设备树和设置', '源码 src/uefi/Platforms', 'UEFI', '文件 xnu-inputs.json', '文件 xnu-patches.list',
                             '文件 kernel.macho', '文件 payload.img'), DIGEST)}
SOURCES = ('package', 'patches', 'scripts', 'configs')
SETTINGS = ('board', 'components', 'kernel')    # board.toml 里编译内核用到的几段，其余的打包时才用
digest = lambda data: hashlib.sha256(data).hexdigest()


def sources(device):
    board = tomllib.loads((Path(device) / 'board.toml').read_text(encoding='utf-8'))
    total = hashlib.sha256(json.dumps({name: board.get(name) for name in SETTINGS}, sort_keys=True).encode())
    files = [p for name in SOURCES for p in (Path(device) / name).rglob('*') if p.is_file()]
    for name, path in sorted((p.relative_to(device).as_posix(), p) for p in files):
        if not {'tests', '__pycache__'} & set(name.split('/')) and path.suffix != '.md':
            total.update(f'{name} {digest(path.read_bytes())}\n'.encode())
    return total.hexdigest()


def contents(data):
    """内核里的固件和插件：{'wifi.amss': 内容}。长度为 0 的是编译时没有的。"""
    magic, _, _, _, commands = struct.unpack_from('<5I', data)
    if magic != 0xfeedfacf:
        sys.exit('不是 64 位的内核文件')
    at, segments, symbols = 32, [], {}
    for _ in range(commands):
        command, size = struct.unpack_from('<2I', data, at)
        if command == 0x19:     # LC_SEGMENT_64
            segments.append(struct.unpack_from('<4Q', data, at + 24))
        elif command == 2:      # LC_SYMTAB
            table, count, names, _ = struct.unpack_from('<4I', data, at + 8)
            for name, _, _, _, value in struct.iter_unpack('<IBBHQ', data[table:table + 16 * count]):
                if data.startswith((b'_gts7l_', b'_camera_sensor_count\0'), names + name):
                    symbols[data[names + name:data.index(b'\0', names + name)].decode()] = value
        at += size

    def read(start, size):
        for base, room, offset, stored in segments:
            if base <= start and start + size <= base + min(room, stored):
                return data[offset + start - base:offset + start - base + size]
        sys.exit(f'内核里的地址 {start:#x} 不在文件里')

    found = {}
    for name, start in sorted(symbols.items()):
        part = re.fullmatch(r'_gts7l_([a-z]+)_(\w+)_start', name)
        if part and (end := symbols.get(name[:-5] + 'end')) is not None:
            found['.'.join(part.groups())] = read(start, end - start)
    if '_camera_sensor_count' in symbols:       # 镜头的资料是编译出来的表，不是一整段
        count = read(symbols['_camera_sensor_count'], 4)
        found['camera.sensors'] = count if any(count) else b''
    return found


def needed(line):
    """启动参数打开的功能需要的内容：{内容: 参数}。"""
    given = dict(a.split('=', 1) for a in line.split() if '=' in a)

    def level(name, default='0'):
        try:
            return int(given.get(name, default), 0)
        except ValueError:
            return 0
    wanted = {part: f'{name}={given[name]}' for name, least, parts in NEEDS if level(name) >= least for part in parts.split()}
    used = level('gts7l-dsp-use', '1') if level('gts7l-dsp') >= 3 else 0
    for part, on in (('dsp.slpi', used & 1), ('dsp.adsp', used & 2), ('dsp.files', used & 1 and level('gts7l-dsp') >= 7)):
        if on:
            wanted.setdefault(part, f'gts7l-dsp={given["gts7l-dsp"]}')
    return wanted


def check(kernel, device, line):
    problems, data = [], Path(kernel).read_bytes()
    built = Path(kernel).with_name('build.txt')
    record = dict(row.split(' ', 1) for row in built.read_text(encoding='utf-8').splitlines()) if built.is_file() else {}
    if record.get('内核') != digest(data):
        problems.append('没有这个内核的编译记录，先运行 src/kernel/build.sh build')
    elif record.get('源码') != sources(device):
        problems.append('内核不是用现在的源码编译的，先运行 src/kernel/build.sh build')
    found, missing = contents(data), {}
    for part, argument in needed(line).items():
        if not found.get(part):
            missing.setdefault((part.split('.')[0], argument), []).append(part)
    problems += [f'{argument} 需要 {"、".join(parts)}，内核里没有。{HOW[group]}' for (group, argument), parts in missing.items()]
    return problems


def seal(lines):
    same = [line for line in lines if not line.startswith(VARIES)]
    return '构建 ' + digest('\n'.join(same).encode())


def load(image):
    """读镜像旁边的清单，确认它说的就是这份镜像。"""
    path = Path(image).with_suffix('.manifest')
    if not path.is_file():
        sys.exit(f'{image} 旁边没有 {path.name}，不能证明它由什么做成')
    lines = path.read_text(encoding='utf-8').splitlines()
    first = re.fullmatch('镜像 ' + REQUIRED['镜像'], lines[0]) if lines else None
    if not first or lines[0].split()[-1] != digest(Path(image).read_bytes()):
        sys.exit(f'{path} 不是这份镜像的清单')
    if lines[-1] != seal(lines[:-1]):
        sys.exit(f'{path} 被改动过，或者是旧格式')
    for name, form in REQUIRED.items():
        found = [line[len(name) + 1:] for line in lines if line.startswith(name + ' ')]
        if len(found) != 1 or not re.fullmatch(form, found[0]):
            sys.exit(f'{path} 里的“{name}”{"不止一项" if len(found) > 1 else "没有内容，或者不是应有的样子" if found else "没有这一项"}，不能用来比较')
    return lines


def effective(image, lines):
    """真正起作用的启动参数：{名字: 参数}。同一个名字写了几次时内核用最后一个，现在的 kernel-args.py 不再这样写。"""
    given, repeated = {}, []
    for argument in next(line for line in lines if line.startswith('内核参数 ')).split()[1:]:
        name = argument.split('=', 1)[0]
        if name in given and name not in repeated:
            repeated.append(name)
        given[name] = argument
    if repeated:
        print(f'{Path(image).name} 里有重复的启动参数，按最后一个比较：{" ".join(repeated)}')
    return given


def same(first, second):
    a, b = load(first), load(second)
    left, right = ([line for line in lines if not line.startswith(VARIES)] for lines in (a, b))
    for sign, lines, other in (('-', left, right), ('+', right, left)):
        for line in lines:
            if line not in other:
                print(sign, line)
    if left != right:
        sys.exit('不是同一次构建')
    arguments = [effective(first, a), effective(second, b)]
    for sign, mine, other in (('-', *arguments), ('+', *reversed(arguments))):
        if extra := [argument for name, argument in mine.items() if other.get(name) != argument]:
            print(sign, '启动参数', *extra)
    firmware = [[line for line in lines if line.startswith('UEFI ')] for lines in (a, b)]
    if firmware[0] != firmware[1]:
        print('UEFI 分别编译，摘要不同，源码相同')
    # 内核逐字节相同，UEFI 只能证明源码相同，参数和 payload.img 可以不同。镜像逐字节相同时另外说明
    print('两份镜像完全相同' if a[0].split()[-1] == b[0].split()[-1] else '内核相同，固件的源码相同')
    print('同一次构建', a[-1].split()[1])


def main(action, *arguments):
    if action == 'sources':
        print(sources(*arguments))
    elif action == 'record':
        kernel, source = Path(arguments[0]), arguments[1]
        kernel.with_name('build.txt').write_text(f'内核 {digest(kernel.read_bytes())}\n源码 {source}\n', encoding='utf-8', newline='\n')
    elif action == 'contents':
        for name, data in contents(Path(arguments[0]).read_bytes()).items():
            print(name, len(data), digest(data) if data else '没有')
    elif action == 'extract':
        Path(arguments[2]).write_bytes(contents(Path(arguments[0]).read_bytes()).get(arguments[1], b''))
    elif action == 'check':
        if problems := check(*arguments):
            print('\n'.join(problems))
            sys.exit(1)
    elif action == 'packed':
        report = json.loads(Path(arguments[0]).read_text(encoding='utf-8'))
        if report.get('kernel_sha256') != digest(Path(arguments[1]).read_bytes()):
            sys.exit('载荷里的内核不是现在的 kernel.macho，打包期间它换过了，重新打包')
    elif action == 'seal':
        lines = sys.stdin.read().splitlines()
        print('\n'.join([*lines, seal(lines)]))
    else:
        same(*arguments)


if __name__ == '__main__':
    counts = {'sources': 1, 'record': 2, 'contents': 1, 'extract': 3, 'check': 3, 'packed': 2, 'seal': 0, 'same': 2}
    if len(sys.argv) < 2 or counts.get(sys.argv[1]) != len(sys.argv) - 2:
        sys.exit(__doc__)
    sys.stdout.reconfigure(encoding='utf-8')
    main(*sys.argv[1:])
