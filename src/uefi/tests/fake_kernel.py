#!/usr/bin/env python3
"""现做一个只有一段数据和符号表的内核文件，供测试使用。fake_kernel.py 输出 [去掉的内容…]；内容写成“wifi.amss”，前面加 = 表示有符号而长度为 0。"""
import struct
import sys
from pathlib import Path

PARTS = {name: name.encode() * 9 for name in (
    'wifi.amss wifi.m3 wifi.board wifi.regdb bluetooth.patch bluetooth.settings gpu.gmu gpu.sqe gpu.zap gpu.zap_segment dsp.slpi dsp.adsp dsp.files '
    'camera.plugin camera.profile camera.profile720').split()}
BASE = 0xfffffff007004000


def build(parts, sensors=3):
    body, symbols = b'', {'_gts7l_wifi_start': 0, '_ath11k_start': 0, '_camera_sensor_count': 0}
    body += struct.pack('<Q', sensors)
    for name, data in parts.items():
        symbol = '_gts7l_' + name.replace('.', '_')
        symbols[symbol + '_start'], symbols[symbol + '_end'] = len(body), len(body) + len(data)
        body += data + bytes(8 + -len(data) % 16)
    names, table = b'\0', b''
    for name, at in symbols.items():
        table += struct.pack('<IBBHQ', len(names), 0xf, 1, 0, BASE + at)
        names += name.encode() + b'\0'
    size = 72 + 24
    start = 32 + size
    segment = struct.pack('<2I16s4Q4I', 0x19, 72, b'__DATA_CONST', BASE, len(body), start, len(body), 1, 1, 0, 0)
    symtab = struct.pack('<6I', 2, 24, start + len(body), len(symbols), start + len(body) + len(table), len(names))
    return struct.pack('<8I', 0xfeedfacf, 0x100000c, 0, 2, 2, size, 0, 0) + segment + symtab + body + table + names


if __name__ == '__main__':
    parts = dict(PARTS)
    for name in sys.argv[2:]:
        if name.startswith('='):
            parts[name[1:]] = b''
        else:
            del parts[name]
    Path(sys.argv[1]).write_bytes(build(parts))
