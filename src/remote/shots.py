#!/usr/bin/env python3
"""取回平板自己截的图（Gts7lDisplay/Screenshot.cpp），存成 PNG，以及状态记录 gts7l-health.txt（Gts7lPower）和重启前的最后记录 gts7l-last.txt（Gts7lPlatform/LastLog.cpp）。
系统写的崩溃报告（*.ips）也一起取回，最多最新的 40 份。平板要在 TWRP 里，只读 ipados-data。

  shots.py extract 镜像 输出目录   从日志已经取回、拼成的稀疏镜像里读出截图。不在取回范围内的，输出一行：名称 大小 起始块 块数 [起始块 块数…]
  shots.py fetch 清单 输出目录      按上面的输出从平板读出其余的，核对每一次读取和校验值，再转成 PNG。有读不出的文件时返回非 0
"""
import hashlib
import os
import pathlib
import re
import shutil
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
        if complete(volume, info['size'], extents):
            save(folder, name, volume.content(info))
        else:
            print(name.replace(' ', '_'), info['size'], *extents)


def complete(volume, size, extents):
    """文件的每一块都已经取回。没有取回的部分在稀疏镜像里全是 0，所以真的全为 0 的块也当作没有，再从平板读一次。
    起始块是 0 的一段是文件自己的空洞，不用取；最后一块之后预留的空间也不看。"""
    left = -(-size // BLOCK)
    for block, count in zip(extents[::2], extents[1::2]):
        if block and not all(any(volume.read(block + i)) for i in range(min(count, left))):
            return False
        left -= min(count, left)
    return left == 0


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
    # Windows 上直接写 bash 会找到 WSL 的那一个，它连不到平板。shutil.which 按 PATH 找，在 Git 的终端里先找到 Git 的
    bash = shutil.which('bash') or 'bash'
    if os.name == 'nt' and pathlib.Path(bash).parent.name.lower() in ('system32', 'windowsapps'):
        sys.exit('找到的 bash 是 WSL 的，请在 Git 的终端里运行')
    return subprocess.run([bash, (HERE / 'pad.sh').as_posix(), *arguments], capture_output=True,
                          env={**os.environ, 'MSYS_NO_PATHCONV': '1'}, **options)


def request(files):
    """让平板把这些文件依次压缩成 /tmp/shots.gz。返回它的 SHA-256，和没有读全的文件的序号。
    dd 读到末尾或读错时，管道和 gzip 都看不出来，所以每一次都检查它的结果和它报告的块数；总长度由 fetch 再核对。
    函数不能叫 r：平板的 mksh 里它是自带的别名，函数不会执行。"""
    reads = '\n'.join(f'copy {n} {block} {count}' for n, (_, _, e) in enumerate(files) for block, count in zip(e[::2], e[1::2]))
    script = f'''cd /tmp && rm -f shots.gz shots.bad || exit
copy() {{
  if [ $2 = 0 ]; then dd if=/dev/zero bs={BLOCK} count=$3 2> shots.err; else dd if={DEVICE} bs={BLOCK} skip=$2 count=$3 2> shots.err; fi || echo $1 >> shots.bad
  n=$(sed -n 's/ records in.*//p' shots.err); [ "${{n:-$3+0}}" = $3+0 ] || echo $1 >> shots.bad
}}
{{
{reads}
}} | gzip -1 > shots.gz || echo all >> shots.bad
if [ -s shots.bad ]; then echo "bad" $(sort -u shots.bad); else sha256sum shots.gz; fi
rm -f shots.bad shots.err
'''
    answer = pad('shell', input=script.encode()).stdout.decode(errors='replace').replace('\r', '')
    if bad := re.search(r'^bad (.*)$', answer, re.M):
        if 'all' in bad[1].split():
            sys.exit('平板的内存盘放不下这些文件')
        return None, set(map(int, bad[1].split()))
    good = re.search(r'^([0-9a-f]{64})\s', answer, re.M)
    return good and good[1], set()


def fetch(listing, folder):
    folder = pathlib.Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    files = [(p[0], int(p[1]), list(map(int, p[2:]))) for p in (line.split() for line in open(listing, encoding='utf-8')) if len(p) > 3 and (p[0].startswith(WANTED) or p[0].endswith('.ips'))]
    if not files:
        sys.exit('清单里没有截图')
    missing = [name for name, size, extents in files if sum(extents[1::2]) * BLOCK < size]
    files = [f for f in files if f[0] not in missing]
    wanted = None
    while files:
        wanted, bad = request(files)
        if not bad:
            break
        # 有一个读不全，后面的内容就都错位了：去掉它，其余的重新读
        missing += [files[i][0] for i in sorted(bad)]
        files = [f for i, f in enumerate(files) if i not in bad]
    if files:
        local = folder / 'shots.gz'
        for _ in range(4):
            pad('pull', '/tmp/shots.gz', str(local).replace('\\', '/'))
            if wanted and local.exists() and hashlib.sha256(local.read_bytes()).hexdigest() == wanted:
                break
        else:
            sys.exit('截图没有取完整')
        pad('shell', input=b'rm -f /tmp/shots.gz\n')
        data, at = zlib.decompress(local.read_bytes(), 31), 0
        local.unlink()
        if len(data) != sum(sum(e[1::2]) for _, _, e in files) * BLOCK:
            sys.exit('取回的长度与清单不符，没有保存')
        for name, size, extents in files:
            body, at = data[at:at + size], at + sum(extents[1::2]) * BLOCK
            save(folder, name, body)
    if missing:
        sys.exit(f'平板读不出 {len(missing)} 个文件：{" ".join(missing)}')


if __name__ == '__main__':
    if len(sys.argv) == 4 and sys.argv[1] == 'extract':
        extract(*sys.argv[2:])
    elif len(sys.argv) == 4 and sys.argv[1] == 'fetch':
        fetch(*sys.argv[2:])
    else:
        sys.exit(__doc__)
