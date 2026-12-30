#!/usr/bin/env python3
"""检查 ../Settings.c：改完以后用 Python 自带的 plistlib 读回来，其余内容必须一样；损坏的文件不能越界访问，也不能被改动。"""
import ctypes
import datetime
import os
import plistlib
import random
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
KEY = 'CAMUserPreferenceCaptureEncodingBehavior'
SECOND = 'CAMUserPreferenceDidPerformSpatialOverCaptureHighEfficiencyUpgrade'
GUARD = b'\xa5' * 64


def build(folder):
    library = Path(folder) / 'settings.so'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined', '-fno-sanitize-recover', '-o', library, HERE.parent / 'Settings.c'], check=True)
    put = ctypes.CDLL(str(library)).settings_put
    put.restype, put.argtypes = ctypes.c_size_t, [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_uint8]
    return put


def change(put, data, value=1, room=None, key=KEY):
    room = 4 * len(data) + 1024 if room is None else room
    buffer = ctypes.create_string_buffer(data + bytes(max(room - len(data), 0)) + GUARD, max(room, len(data)) + len(GUARD))
    size = put(buffer, len(data), room, key.encode(), value)
    assert buffer.raw[-len(GUARD):] == GUARD, '写到了缓冲区外面'
    assert size or buffer.raw[:len(data)] == data, '失败时改动了内容'
    return buffer.raw[:size]


def main():
    with tempfile.TemporaryDirectory() as folder:
        put = build(folder)
        base = {'CAMUserPreferenceGrid': True, 'date': datetime.datetime(2026, 1, 2), 'x': 1.5, 'nested': {'a': [1, 2, {'b': b'data'}]}, '名称': '相机', 'n': -3}
        many = {f'key {i}': i % 90 for i in range(80)}
        for old in ({}, {'a': 1}, base, base | many, {f'k{i}': i for i in range(300)}, {f'k{i}': [i, str(i)] for i in range(700)}):
            for before in ({}, {KEY: 0}, {KEY: 1}, {KEY: 2}, {KEY: 'text'}, {KEY: 70000}):
                data = plistlib.dumps(old | before, fmt=plistlib.FMT_BINARY)
                new = change(put, data)
                assert plistlib.loads(new) == old | {KEY: 1}, (len(old), before)
                assert (new == data) == (before == {KEY: 1})
                assert change(put, new) == new                     # 第二次开机时不再改变
                assert plistlib.loads(change(put, new, 0)) == old | {KEY: 0}
                both = change(put, new, key=SECOND)                # 开机时接连改两项
                assert plistlib.loads(both) == old | {KEY: 1, SECOND: 1}
                assert change(put, both) == both == change(put, both, key=SECOND)
                assert not change(put, data, room=len(data)) or before == {KEY: 1}
        full = plistlib.dumps({f'k{i}': 1 for i in range(253)}, fmt=plistlib.FMT_BINARY)      # 编号只有一个字节，装不下新的两个
        assert plistlib.loads(change(put, full) or full) in (plistlib.loads(full), plistlib.loads(full) | {KEY: 1})
        for bad in (b'', b'bplist00', plistlib.dumps(base), plistlib.dumps([1, 2], fmt=plistlib.FMT_BINARY), plistlib.dumps('x', fmt=plistlib.FMT_BINARY)):
            assert change(put, bad) == b''
        random.seed(1)
        good, changed = plistlib.dumps(base | {KEY: 0}, fmt=plistlib.FMT_BINARY), 0
        for _ in range(60000):
            data = bytearray(good)
            for _ in range(random.randint(1, 4)):
                data[random.randrange(len(data) - 40, len(data)) if random.random() < 0.5 else random.randrange(len(data))] = random.randrange(256)
            changed += bool(change(put, bytes(data)))
        print(f'all checks passed ({changed} of 60000 damaged files were still readable)')


if __name__ == '__main__':
    sys.exit(main())
