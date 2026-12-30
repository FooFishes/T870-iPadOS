#!/usr/bin/env python3
"""从 Apple 的 IPSW 取出 App Cryptex：iPadOS 把 Safari 等应用的后台组件放在这个单独的系统镜像里，约 10 MB。

  app-cryptex.py IPSW 输出目录     写出 app-cryptex.dmg（APFS 镜像）和 app-cryptex.trustcache（信任列表）

已经取出、大小和 CRC 都相同时不重写。内核编译时会把镜像放进内核（build-gts7l-ufs.py），打包时把信任列表加进启动镜像（src/uefi/build.sh）。"""
from pathlib import Path
import plistlib
import sys
import zipfile
import zlib


def members(ipsw):
    """清单里这个镜像和它的信任列表在 IPSW 中的路径。各机型的条目相同，不同时不猜。"""
    manifest = plistlib.loads(ipsw.read('BuildManifest.plist'))
    found = {(entry['Cryptex1,AppOS']['Info']['Path'], entry['Cryptex1,AppTrustCache']['Info']['Path'])
             for entry in (identity['Manifest'] for identity in manifest['BuildIdentities']) if 'Cryptex1,AppOS' in entry}
    if len(found) != 1:
        raise SystemExit(f'IPSW 里的 App Cryptex 有 {len(found)} 种，应当只有 1 种')
    return found.pop()


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    out = Path(sys.argv[2])
    with zipfile.ZipFile(sys.argv[1]) as ipsw:
        for name, path in zip(members(ipsw), (out / 'app-cryptex.dmg', out / 'app-cryptex.trustcache')):
            info = ipsw.getinfo(name)
            if path.is_file() and path.stat().st_size == info.file_size and zlib.crc32(path.read_bytes()) == info.CRC:
                continue
            part = path.with_suffix('.part')
            part.write_bytes(ipsw.read(name))
            part.replace(path)
            print(f'{path.name}：{info.file_size} 字节')


if __name__ == '__main__':
    main()
