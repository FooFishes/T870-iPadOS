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
ABSENT, RAW, OTHER = range(3)
KEEP, CHANGED, CHOSEN, WAIT, LEFT, FAILED = range(6)
MISSING = 2                                 # 读记录文件的结果；2 是 ENOENT


class Value(ctypes.Structure):
    _fields_ = [('kind', ctypes.c_uint8), ('size', ctypes.c_uint8), ('raw', ctypes.c_uint8 * 17)]

    def shown(self):
        return {ABSENT: None, OTHER: 'other'}.get(self.kind) if self.kind != RAW else bytes(self.raw[:self.size])


RECORD = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.POINTER(ctypes.c_char), ctypes.c_size_t)


class Steps(ctypes.Structure):
    _fields_ = [('context', ctypes.c_void_p), ('save_record', RECORD), ('save_settings', RECORD)]


class Job(ctypes.Structure):
    _fields_ = [('keys', ctypes.c_char_p * 2), ('wanted', ctypes.c_uint8), ('data', ctypes.c_void_p), ('size', ctypes.c_size_t), ('room', ctypes.c_size_t), ('most', ctypes.c_size_t),
                ('record_error', ctypes.c_int), ('record', ctypes.c_char_p), ('record_size', ctypes.c_size_t),
                ('on', ctypes.c_bool), ('error', ctypes.c_int), ('unfinished', ctypes.c_int), ('now', Value * 2)]


def build(folder):
    library = Path(folder) / 'settings.so'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined', '-fno-sanitize-recover', '-o', library, HERE.parent / 'Settings.c'], check=True)
    put, get, same, apply = (getattr(ctypes.CDLL(str(library)), f'settings_{name}') for name in ('put', 'get', 'is', 'apply'))
    put.restype, put.argtypes = ctypes.c_size_t, [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_uint8]
    get.restype, get.argtypes = ctypes.c_bool, [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.POINTER(Value)]
    same.restype, same.argtypes = ctypes.c_bool, [ctypes.POINTER(Value), ctypes.c_uint8]
    apply.argtypes = [ctypes.POINTER(Steps), ctypes.POINTER(Job)]

    def value(data, key=KEY):                   # 不认识的文件返回 False；没有这一项是 None；说不清是 'other'；否则是文件里的原样
        v = Value()
        return v.shown() if get(data, len(data), key.encode(), v) else False

    def wanted(data, number, key=KEY):
        v = Value()
        return get(data, len(data), key.encode(), v) and same(v, number)
    return put, value, wanted, apply


class Tablet:
    """平板上的两个文件，和中途断电"""
    def __init__(self, apply, settings, record=None):
        self.apply, self.settings, self.record, self.writes = apply, settings, record, []

    def start(self, dies=None, landed=False, record_error=None):
        """开机一次。写到第 dies 次（从 0 数）时断电，landed：那一次已经写进去了"""
        self.writes, dead = [], False

        def save(name):
            def one(_, data, size):
                nonlocal dead
                if dead:
                    return 5
                dead = dies == len(self.writes)
                self.writes.append(name)
                if not dead or landed:
                    setattr(self, name, data[:size])
                return 5 if dead else 0
            return RECORD(one)
        steps = Steps(None, save('record'), save('settings'))
        room = 8 * len(self.settings) + 1024
        data = ctypes.create_string_buffer(self.settings, room)
        error = record_error if record_error is not None else 0 if self.record is not None else MISSING
        job = Job((KEY.encode(), SECOND.encode()), 1, ctypes.addressof(data), len(self.settings), room, 256 * 1024, error, self.record, len(self.record or b''))
        self.step, self.job = self.apply(steps, job), job
        return self.step

    @property
    def values(self):
        return plistlib.loads(self.settings)

    def choose(self, value):
        self.settings = plistlib.dumps(self.values | {KEY: value}, fmt=plistlib.FMT_BINARY)

    def recorded(self):
        """从记录恢复出原来的两项"""
        lines, found = self.record.decode().splitlines(), {}
        assert lines[0] in ('state: started', 'state: finished') and len(lines) == 3
        for line, name, key in zip(lines[1:], ('format before: ', 'upgrade before: '), (KEY, SECOND)):
            assert line.startswith(name)
            text = line[len(name):]
            if text != 'not set':
                raw = bytes.fromhex(text[4:]) if text.startswith('raw ') else bytes((0x10, int(text)))
                empty = plistlib.dumps({'a': 1}, fmt=plistlib.FMT_BINARY)      # 把这个对象接在一个小文件里读回来
                body = b'bplist00' + b'\xd1\x01\x02' + b'\x51a' + raw
                found[key] = plistlib.loads(body + bytes((8, 11, 13)) + empty[-32:-26] + bytes((1, 1)) + (3).to_bytes(8, 'big') + bytes(8) + len(body).to_bytes(8, 'big'))['a']
        return lines[0][7:], found


def migrations(apply):
    simple, wide = [None, 0, 1, 2, 200, 300, -1, 70000, 2 ** 40, True, False, 1.5, datetime.datetime(2026, 1, 2)], ['text', [1], {'a': 1}, b'data']
    said = lambda value: value is True or (value == 1 and isinstance(value, int))
    exact = lambda a, b: a.keys() == b.keys() and all(type(a[k]) is type(b[k]) and a[k] == b[k] for k in a)
    count = 0
    for before in simple + wide:
        for second in simple + wide:
            old = {k: v for k, v in ((KEY, before), (SECOND, second)) if v is not None}
            fresh = lambda: Tablet(apply, plistlib.dumps({'x': 5} | old, fmt=plistlib.FMT_BINARY))
            t = fresh()
            impossible = any(not said(v) and any(v is w for w in wide) for v in (before, second))
            if impossible:                      # 恢复不了的，不改
                assert t.start() == LEFT and not t.writes and t.job.on == said(before), (before, second)
                continue
            already = said(before) and said(second)
            assert t.start() == (KEEP if already else CHANGED) and t.job.on, (before, second)
            assert t.writes == (['record'] if already else ['record', 'settings', 'record'])
            state, found = t.recorded()
            assert state == 'finished' and exact(found, old), (old, found)
            assert said(t.values[KEY]) and said(t.values[SECOND]) and t.values['x'] == 5
            assert t.start() == KEEP and not t.writes
            # 用户另选一个：以后都不动它。选回来也可以
            for choice in (0, 2, 'text', before if before is not None and not said(before) else 0):
                t.choose(choice)
                assert t.start() == CHOSEN and not t.writes and not t.job.on and t.values[KEY] == choice
            t.choose(1)
            assert t.start() == KEEP and t.job.on
            # 设置被还原：重新改，记录里还是最早的
            t.settings = plistlib.dumps({'x': 6}, fmt=plistlib.FMT_BINARY)
            assert t.start() == CHANGED and t.values == {'x': 6, KEY: 1, SECOND: 1} and exact(t.recorded()[1], old)
            if already:
                continue
            # 在每一次写的前后断电
            for dies in range(3):
                for landed in (False, True):
                    t = fresh()
                    t.start(dies, landed)
                    replaced = said(t.values.get(KEY)) and said(t.values.get(SECOND))
                    assert replaced == (dies == 2 or (dies == 1 and landed))
                    if t.values != {'x': 5} | old:      # 动过设置，就一定已经有原来的值
                        assert exact(t.recorded()[1], old), (old, dies, landed)
                    now = (t.settings, t.record)
                    assert t.start() in (KEEP, CHANGED) and t.job.on and t.recorded()[0] == 'finished' and exact(t.recorded()[1], old), (old, dies, landed)
                    assert t.start() == KEEP and not t.writes
                    # 断电之后、下次开机之前（或者那次最后的记录只是没有写成），用户选了别的
                    for choice in (0, 2, 3):
                        t.settings, t.record = now
                        if t.record is None:
                            continue
                        t.choose(choice)
                        unsure = choice == before and not (replaced and not said(second))        # 和原来的值一样，而且看不出已经改过
                        step = t.start()
                        if unsure:
                            continue
                        assert step == CHOSEN and t.values[KEY] == choice and t.recorded()[0] == 'finished', (old, dies, landed, choice)
                        assert t.start() == CHOSEN and not t.writes
                    count += 1
            # 记录读不出来不等于没有：这次什么也不改
            for error in (1, 5, 12, 13, 20, 60, -1):
                t = fresh()
                assert t.start(record_error=error) == WAIT and not t.writes and t.job.on == said(before)
    # 以前的记录：只有一行的、两行的都是改完之后写的。other 恢复不了，照原样留着；当时没有记第二项，现在的就是它原来的
    for text, first, second in ((b'format before: 0\n', b'0', b'not set'), (b'format before: not set\n', b'not set', b'not set'), (b'format before: 0\nupgrade before: not set\n', b'0', b'not set'),
                                (b'format before: 2\nupgrade before: other\n', b'2', b'not set'), (b'', b'other', b'not set'), (b'\xff' * 100, b'other', b'not set')):
        t = Tablet(apply, plistlib.dumps({KEY: 1, SECOND: 1}, fmt=plistlib.FMT_BINARY), text)
        assert t.start() == KEEP and not t.writes and t.record == text
        t = Tablet(apply, plistlib.dumps({KEY: 0, SECOND: 1}, fmt=plistlib.FMT_BINARY), text)
        assert t.start() == CHOSEN and not t.writes
        t = Tablet(apply, plistlib.dumps({KEY: 1}, fmt=plistlib.FMT_BINARY), text)
        assert t.start() == CHANGED and t.values == {KEY: 1, SECOND: 1} and t.record == b'state: finished\nformat before: ' + first + b'\nupgrade before: ' + second + b'\n', t.record
    # 不认识的设置文件：不写记录
    for bad in (b'', b'bplist00', plistlib.dumps({KEY: 0})):
        for record in (None, b'format before: 0\n'):
            t = Tablet(apply, bad, record)
            assert t.start() == FAILED and not t.writes and t.job.error == 79 and not t.job.on
    return count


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
        put, get, wanted, apply = build(folder)
        interrupted = migrations(apply)
        base = {'CAMUserPreferenceGrid': True, 'date': datetime.datetime(2026, 1, 2), 'x': 1.5, 'nested': {'a': [1, 2, {'b': b'data'}]}, '名称': '相机', 'n': -3}
        many = {f'key {i}': i % 90 for i in range(80)}
        for old in ({}, {'a': 1}, base, base | many, {f'k{i}': i for i in range(300)}, {f'k{i}': [i, str(i)] for i in range(700)}):
            for before in ({}, {KEY: 0}, {KEY: 1}, {KEY: 2}, {KEY: 'text'}, {KEY: 70000}):
                data = plistlib.dumps(old | before, fmt=plistlib.FMT_BINARY)
                new = change(put, data)
                now = before.get(KEY)
                assert get(data) == {None: None, 'text': 'other', 70000: b'\x12\x00\x01\x11\x70'}.get(now, bytes((0x10, now)) if now in (0, 1, 2) else 0)
                assert wanted(new, 1) and not wanted(new, 0) and get(new, SECOND) is None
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
                assert change(put, result) == result and wanted(result, 1) and len(plistlib.loads(result)) == count + 1 + (result is both)
        # 键也可以存成 UTF-16。认不出时会多出一个同名的键，系统用哪一个就不一定了
        data = plistlib.dumps({KEY[:-1] + '名': 0, 'a': 1}, fmt=plistlib.FMT_BINARY)
        wide = data.replace((KEY[:-1] + '名').encode('utf-16-be'), KEY.encode('utf-16-be'))
        assert wide != data and plistlib.loads(wide) == {KEY: 0, 'a': 1}
        new = change(put, wide)
        assert plistlib.loads(new) == {KEY: 1, 'a': 1} and entries(new) == 2
        # 已经有两个同名的键时，两个都要改
        other = KEY[:-1] + 'x'
        twice = change(put, wide, 0, key=other).replace(other.encode(), KEY.encode())
        assert get(twice) == bytes((0x10, 0))
        assert get(change(put, wide, 2, key=other).replace(other.encode(), KEY.encode())) == 'other'       # 两个不一样
        new = change(put, twice)
        assert entries(new) == 3 and wanted(new, 1)
        assert plistlib.loads(new.replace(KEY.encode('utf-16-be'), other.encode('utf-16-be'))) == {KEY: 1, other: 1, 'a': 1}
        for bad in (b'', b'bplist00', plistlib.dumps(base), plistlib.dumps([1, 2], fmt=plistlib.FMT_BINARY), plistlib.dumps('x', fmt=plistlib.FMT_BINARY)):
            assert change(put, bad) == b'' and get(bad) is False
        random.seed(1)
        good, changed = plistlib.dumps(base | {KEY: 0}, fmt=plistlib.FMT_BINARY), 0
        for _ in range(60000):
            data = bytearray(good)
            for _ in range(random.randint(1, 4)):
                data[random.randrange(len(data) - 40, len(data)) if random.random() < 0.5 else random.randrange(len(data))] = random.randrange(256)
            changed += bool(change(put, bytes(data)))
            get(bytes(data))
        print(f'all checks passed ({changed} of 60000 damaged files were still readable, {interrupted} interrupted migrations)')


if __name__ == '__main__':
    sys.exit(main())
