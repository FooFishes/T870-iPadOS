#!/usr/bin/env python3
"""取回平板自己截的图（Gts7lDisplay/Screenshot.cpp），存成 PNG，以及状态记录 gts7l-health.txt（Gts7lPower）和重启前的最后记录 gts7l-last.txt（Gts7lPlatform/LastLog.cpp）。
系统写的崩溃报告（*.ips）也一起取回，最多最新的 40 份。平板要在 TWRP 里，只读 ipados-data。

  shots.py extract 镜像 输出目录   从日志已经取回、拼成的稀疏镜像里读出截图。不在取回范围内的，输出一行：名称 大小 起始块 块数 [起始块 块数…]
  shots.py fetch 清单 输出目录      按上面的输出从平板读出其余的，核对校验值，再转成 PNG
"""
import hashlib
import os
import pathlib
import struct
import subprocess
import sys
import zlib

HERE = pathlib.Path(__file__).resolve().parent
DEVICE = '/dev/block/sda39'
BLOCK = 4096
WANTED = ('gts7l-shot-', 'gts7l-health', 'gts7l-last')
REPORTS = ('mobile/Library/Logs/CrashReporter', 'root/Library/Logs/CrashReporter')


def reports(volume, apfs):
    found = []
    for path in REPORTS:
        number = apfs.ROOT_DIR
        for part in path.split('/'):
            number = dict(volume.children(number)).get(part) if number else None
        found += [item for item in (volume.children(number) if number else ()) if item[0].endswith('.ips')]
    return sorted(found, key=lambda item: item[1])[-40:]


def extract(image, folder):
    sys.path.insert(0, str(HERE.parent / 'system'))
    import apfs
    volume, folder = apfs.Volume(image), pathlib.Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    wanted = [item for item in sorted(volume.children(apfs.ROOT_DIR)) if item[0].startswith(WANTED)]
    for name, number in wanted + reports(volume, apfs):
        info, extents = volume.inode(number), []
        for _, value in volume.records(info['private'], apfs.EXTENT):
            length, block = struct.unpack_from('<QQ', value)
            extents += [block, (length & (1 << 56) - 1) // BLOCK]
        # 没有取回的部分在稀疏镜像里全是 0
        if all(any(volume.read(block + i)) for block, count in zip(extents[::2], extents[1::2]) for i in (0, count - 2 if count > 2 else 0)):
            save(folder, name, volume.content(info))
        else:
            print(name.replace(' ', '_'), info['size'], *extents)


def save(folder, name, data):
    if name.endswith(('.txt', '.ips')):
        (folder / name).write_bytes(data)
        return
    try:
        (folder / name.replace('.bmp', '.png')).write_bytes(png(data))
        print('已保存', name, file=sys.stderr)
    except (ValueError, struct.error) as error:
        print('不能转换', name, error, file=sys.stderr)


def png(data):
    """只处理自己写的那种 BMP：32 位、从上往下。"""
    offset, _, width, height, _, bits = struct.unpack_from('<IIiiHH', data, 10)
    if data[:2] != b'BM' or bits != 32 or height >= 0:
        raise ValueError('不是截图')
    height, row = -height, width * 4
    lines = bytearray()
    for y in range(height):
        line = data[offset + y * row:offset + (y + 1) * row]
        rgb = bytearray(width * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = line[2::4], line[1::4], line[0::4]
        lines += b'\0' + rgb
    chunk = lambda kind, body: struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body))
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(bytes(lines), 6)) + chunk(b'IEND', b'')


def pad(*arguments, **options):
    # Windows 上直接写 bash 会找到 WSL 的那一个，它连不到平板
    git = pathlib.Path(os.environ.get('ProgramFiles', ''), 'Git', 'bin', 'bash.exe')
    return subprocess.run([str(git) if git.exists() else 'bash', (HERE / 'pad.sh').as_posix(), *arguments], capture_output=True,
                          env={**os.environ, 'MSYS_NO_PATHCONV': '1'}, **options)


def fetch(listing, folder):
    folder = pathlib.Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    files = [(p[0], int(p[1]), list(map(int, p[2:]))) for p in (line.split() for line in open(listing, encoding='utf-8')) if len(p) > 3 and (p[0].startswith(WANTED) or p[0].endswith('.ips'))]
    if not files:
        sys.exit('清单里没有截图')
    reads = '; '.join(f'dd if={DEVICE} bs={BLOCK} skip={block} count={count} 2>/dev/null' for _, _, e in files for block, count in zip(e[::2], e[1::2]))
    script = f'cd /tmp && {{ {reads}; }} | gzip -1 > shots.gz && sha256sum shots.gz\n'
    wanted = pad('shell', input=script.encode()).stdout.decode(errors='replace').split()
    local = folder / 'shots.gz'
    for _ in range(4):
        pad('pull', '/tmp/shots.gz', str(local).replace('\\', '/'))
        if wanted and local.exists() and hashlib.sha256(local.read_bytes()).hexdigest() == wanted[0]:
            break
    else:
        sys.exit('截图没有取完整')
    pad('shell', input=b'rm -f /tmp/shots.gz\n')
    data, at = zlib.decompress(local.read_bytes(), 31), 0
    local.unlink()
    for name, size, extents in files:
        body, at = data[at:at + size], at + sum(extents[1::2]) * BLOCK
        save(folder, name, body)


if __name__ == '__main__':
    if len(sys.argv) == 4 and sys.argv[1] == 'extract':
        extract(*sys.argv[2:])
    elif len(sys.argv) == 4 and sys.argv[1] == 'fetch':
        fetch(*sys.argv[2:])
    else:
        sys.exit(__doc__)
