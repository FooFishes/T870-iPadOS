#!/usr/bin/env python3
"""从 Apple 的 IPSW 取出 App Cryptex：iPadOS 把 Safari 等应用的后台组件放在这个单独的系统镜像里，约 10 MB。

  app-cryptex.py IPSW 空目录     写出 image（APFS 镜像）、trust（它的信任列表）和 uuid（卷的编号，16 字节）

由 build.sh 在每次编译内核时调用，每次用一个新目录。三样一起编译进内核（build-gts7l-ufs.py），打包时再从内核里取信任列表
（src/uefi/build.sh），所以镜像和信任列表总是出自同一个 IPSW。"""
from hashlib import sha384
from pathlib import Path
import plistlib
import sys
import zipfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'system'))
import apfs  # noqa: E402

PARTS = ('Cryptex1,AppOS', 'Cryptex1,AppTrustCache')
PROGRAM = '/usr/libexec/webbookmarksd'      # 取它来确认镜像里真的是需要的东西


def members(ipsw):
    """清单里这个镜像和它的信任列表，各是（在 IPSW 中的路径，SHA-384）。各机型的条目相同，不同时不猜。"""
    found = set()
    for identity in plistlib.loads(ipsw.read('BuildManifest.plist'))['BuildIdentities']:
        have = [part for part in PARTS if part in identity['Manifest']]
        if have:
            found.add(tuple((entry['Info']['Path'], entry['Digest']) if (entry := identity['Manifest'].get(part)) else None for part in PARTS))
    if len(found) != 1 or None in next(iter(found)):
        sys.exit(f'IPSW 的清单里，App Cryptex 和信任列表应当正好是一组：{sorted(map(str, found))}')
    return found.pop()


def has(volume, path):
    inode = 2                               # 根目录
    for name in path.strip('/').split('/'):
        inode = dict(volume.children(inode)).get(name)
        if inode is None:
            return False
    return True


def extract(source, folder):
    folder = Path(folder)
    if any(folder.iterdir()):
        sys.exit(f'{folder} 不是空目录')
    with zipfile.ZipFile(source) as ipsw:
        names, digests = zip(*members(ipsw))
        image, trust = parts = [ipsw.read(name) for name in names]
    for name, data, digest in zip(names, parts, digests):
        if sha384(data).digest() != digest:
            sys.exit(f'{name} 与清单里的摘要不符')
    (folder / 'image').write_bytes(image)
    volume = apfs.Volume(folder / 'image')
    if len(image) % apfs.BLOCK or volume.name != 'AppCryptex' or not has(volume, PROGRAM):
        sys.exit(f'{names[0]} 里不是 App Cryptex')
    (folder / 'uuid').write_bytes(volume.super[240:256])
    (folder / 'trust').write_bytes(trust)
    print(f'App Cryptex：{names[0]} {len(image)} 字节，信任列表 {len(trust)} 字节')


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    extract(*sys.argv[1:])
