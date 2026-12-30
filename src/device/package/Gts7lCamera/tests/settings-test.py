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
ABSENT, OTHER, UNKNOWN = -1, -2, -3
KEEP, CHANGE, CHOSEN, WAIT = range(4)
RECORDED, MISSING = 0, 2                    # 打开记录文件的结果；2 是 ENOENT


def build(folder):
    library = Path(folder) / 'settings.so'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined', '-fno-sanitize-recover', '-o', library, HERE.parent / 'Settings.c'], check=True)
    put, get, decide = (getattr(ctypes.CDLL(str(library)), f'settings_{name}') for name in ('put', 'get', 'decide'))
    put.restype, put.argtypes = ctypes.c_size_t, [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_uint8]
    get.restype, get.argtypes = ctypes.c_int, [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p]
    decide.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_uint8]
    return put, get, decide


def change(put, data, value=1, room=None, key=KEY):
    room = 4 * len(data) + 1024 if room is None else room
    buffer = ctypes.create_string_buffer(data + bytes(max(room - len(data), 0)) + GUARD, max(room, len(data)) + len(GUARD))
    size = put(buffer, len(data), room, key.encode(), value)
    assert buffer.raw[-len(GUARD):] == GUARD, '写到了缓冲区外面'
    assert size or buffer.raw[:len(data)] == data, '失败时改动了内容'
    return buffer.raw[:size]


def entries(data):
    """最外层字典有几项，重复的键也算。plistlib 读出来的字典看不出重复。"""
    offset_size, id_size = data[-26], data[-25]
    top, table = int.from_bytes(data[-16:-8], 'big'), int.from_bytes(data[-8:], 'big')
    at = int.from_bytes(data[table + top * offset_size:table + (top + 1) * offset_size], 'big')
    if data[at] & 15 < 15:
        return data[at] & 15
    size = 1 << (data[at + 1] & 15)
    return int.from_bytes(data[at + 2:at + 2 + size], 'big')


def main():
    with tempfile.TemporaryDirectory() as folder:
        put, get, decide = build(folder)
        base = {'CAMUserPreferenceGrid': True, 'date': datetime.datetime(2026, 1, 2), 'x': 1.5, 'nested': {'a': [1, 2, {'b': b'data'}]}, '名称': '相机', 'n': -3}
        many = {f'key {i}': i % 90 for i in range(80)}
        for old in ({}, {'a': 1}, base, base | many, {f'k{i}': i for i in range(300)}, {f'k{i}': [i, str(i)] for i in range(700)}):
            for before in ({}, {KEY: 0}, {KEY: 1}, {KEY: 2}, {KEY: 'text'}, {KEY: 70000}):
                data = plistlib.dumps(old | before, fmt=plistlib.FMT_BINARY)
                new = change(put, data)
                now = before.get(KEY, ABSENT)
                assert get(data, len(data), KEY.encode()) == (now if now in (0, 1, 2, ABSENT) else OTHER)
                assert get(new, len(new), KEY.encode()) == 1 and get(new, len(new), SECOND.encode()) == ABSENT
                assert plistlib.loads(new) == old | {KEY: 1}, (len(old), before)
                assert (new == data) == (before == {KEY: 1})
                assert change(put, new) == new                     # 第二次开机时不再改变
                assert plistlib.loads(change(put, new, 0)) == old | {KEY: 0}
                both = change(put, new, key=SECOND)                # 开机时接连改两项
                assert plistlib.loads(both) == old | {KEY: 1, SECOND: 1}
                assert change(put, both) == both == change(put, both, key=SECOND)
                assert not change(put, data, room=len(data)) or before == {KEY: 1}
        # 编号只有一个字节时最多 256 个对象。装不下新的两个时，所有的数组和字典都要改用两个字节的编号
        for count in range(124, 131):
            for extra in ({}, {'list': [1, 'a', [2, {'b': [3]}]], 'more': {'c': {'d': 'e'}, '名称': b'data'}}):
                old = {f'k{i}': 1000 + i for i in range(count)} | extra
                for before in ({}, {KEY: 0}):
                    new = change(put, plistlib.dumps(old | before, fmt=plistlib.FMT_BINARY))
                    assert new and plistlib.loads(new) == old | {KEY: 1}, (count, bool(extra), before)
                    assert change(put, new) == new
        # 对象很多时：写出来的必须自己也认得，否则下次开机就改不动了。编号最多两个字节，装不下时原样退回
        for count in (*range(4088, 4100), 32000, *range(32762, 32769)):
            data = plistlib.dumps({f'k{i}': 70000 + i for i in range(count)}, fmt=plistlib.FMT_BINARY)
            assert int.from_bytes(data[-24:-16], 'big') == 2 * count + 1
            new = change(put, data)
            both = change(put, new, key=SECOND) if new else b''
            assert bool(new) == (2 * count + 3 <= 65536) and bool(both) == (2 * count + 5 <= 65536), count
            for result in filter(None, (new, both)):
                assert change(put, result) == result and get(result, len(result), KEY.encode()) == 1 and len(plistlib.loads(result)) == count + 1 + (result is both)
        # 开机时的取舍：没有记录时改一次；有了记录，别的值都是用户选的；整项消失是还原了设置
        assert [decide(now, MISSING, 1) for now in (1, 0, 2, OTHER, ABSENT)] == [KEEP, CHANGE, CHANGE, CHANGE, CHANGE]
        assert [decide(now, RECORDED, 1) for now in (1, 0, 2, OTHER, ABSENT)] == [KEEP, CHOSEN, CHOSEN, CHOSEN, CHANGE]
        # 记录读不出来不等于没有（EPERM、EIO、ENOMEM、EACCES……）：这次什么也不改
        assert all(decide(now, error, 1) == WAIT for now in (1, 0, 2, OTHER, ABSENT) for error in (1, 5, 12, 13, 20, 60, -1))
        # 键也可以存成 UTF-16。认不出时会多出一个同名的键，系统用哪一个就不一定了
        data = plistlib.dumps({KEY[:-1] + '名': 0, 'a': 1}, fmt=plistlib.FMT_BINARY)
        wide = data.replace((KEY[:-1] + '名').encode('utf-16-be'), KEY.encode('utf-16-be'))
        assert wide != data and plistlib.loads(wide) == {KEY: 0, 'a': 1}
        new = change(put, wide)
        assert plistlib.loads(new) == {KEY: 1, 'a': 1} and entries(new) == 2
        # 已经有两个同名的键时，两个都要改
        other = KEY[:-1] + 'x'
        twice = change(put, wide, 0, key=other).replace(other.encode(), KEY.encode())
        assert get(twice, len(twice), KEY.encode()) == 0
        new = change(put, twice)
        assert entries(new) == 3 and get(new, len(new), KEY.encode()) == 1
        assert plistlib.loads(new.replace(KEY.encode('utf-16-be'), other.encode('utf-16-be'))) == {KEY: 1, other: 1, 'a': 1}
        for bad in (b'', b'bplist00', plistlib.dumps(base), plistlib.dumps([1, 2], fmt=plistlib.FMT_BINARY), plistlib.dumps('x', fmt=plistlib.FMT_BINARY)):
            assert change(put, bad) == b'' and get(bad, len(bad), KEY.encode()) == UNKNOWN
        random.seed(1)
        good, changed = plistlib.dumps(base | {KEY: 0}, fmt=plistlib.FMT_BINARY), 0
        for _ in range(60000):
            data = bytearray(good)
            for _ in range(random.randint(1, 4)):
                data[random.randrange(len(data) - 40, len(data)) if random.random() < 0.5 else random.randrange(len(data))] = random.randrange(256)
            changed += bool(change(put, bytes(data)))
            get(bytes(data), len(data), KEY.encode())
        print(f'all checks passed ({changed} of 60000 damaged files were still readable)')


if __name__ == '__main__':
    sys.exit(main())
