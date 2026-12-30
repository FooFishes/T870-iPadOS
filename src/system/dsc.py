#!/usr/bin/env python3
"""查看 dyld 缓存里的系统库，用来弄清系统在什么条件下报某个错误。只读。

  dsc.py <缓存目录> find <文字>                 哪些映像里有这段文字
  dsc.py <缓存目录> uses <映像> <文字或地址>    这个映像里哪些函数用到它，列出函数名和地址
  dsc.py <缓存目录> calls <映像> <函数名或地址>  这个映像里哪些地方直接调用它
  dsc.py <缓存目录> refs <映像> <文字或地址>    这个映像的数据里哪些指针指向它，列出位置和后面的 4 个值
  dsc.py <缓存目录> dis <映像> <函数名或地址> [条数]   反汇编，标出调用的函数和引用的文字
  dsc.py <缓存目录> names <映像> <正则>         列出函数名

缓存目录是从 SystemOS 卷导出的 /System/Library/Caches/com.apple.dyld（apfs.py）。反汇编需要 clang 和 llvm-objdump。
"""
import array
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from stuck import Cache, commands


def sections(cache, start):
    """映像的各个段：名称、地址、大小"""
    data, where = cache.locate(start)
    for kind, command in commands(data, where):
        if kind != 0x19:
            continue
        count, = struct.unpack_from('<I', data, command + 64)
        for i in range(count):
            at = command + 72 + 80 * i
            name = data[at:at + 16].rstrip(b'\0').decode()
            segment = data[at + 16:at + 32].rstrip(b'\0').decode()
            address, size = struct.unpack_from('<QQ', data, at + 32)
            yield f'{segment},{name}', address, size


def image(cache, name):
    found = [(size, s) for s, size, n in cache.images if n == name] or sys.exit(f'没有映像 {name}')
    return max(found)[1]   # 有的框架和它的辅助功能插件同名，取大的


def read(cache, address, size):
    data, at = cache.locate(address)
    return data[at:at + size]


def find(cache, needle):
    for start, size, offset, data in cache.maps:
        at = data.find(needle, offset, offset + size)
        while at >= 0:
            yield start + at - offset
            at = data.find(needle, at + 1, offset + size)


def owner(cache, address):
    for start, _, name in cache.images:
        for section, first, size in sections(cache, start):
            if first <= address < first + size:
                return f'{name} {section}'
    return '?'


def pointer(cache, raw):
    """数据段里的指针。高位另有用途；有的缓存存完整地址，有的存相对基址的偏移"""
    value = raw & 0xffffffffff
    return value if value >= cache.base else cache.base + value


def literal(cache, address):
    """这个地址上的 C 字符串或 CFString 的内容"""
    try:
        data, at = cache.locate(address)
    except KeyError:
        return None
    end = data.find(b'\0', at, at + 200)
    raw = data[at:end] if end > at else b''
    if len(raw) >= 2 and all(32 <= c < 127 or c in (9, 10) for c in raw):
        return raw.decode()
    if address % 8 == 0 and len(data) >= at + 32:
        where, length = struct.unpack_from('<QQ', data, at + 16)
        if 0 < length < 400:
            try:
                raw = read(cache, pointer(cache, where), length)
            except KeyError:
                return None
            if len(raw) == length and all(32 <= c < 127 or c in (9, 10) for c in raw):
                return '@' + raw.decode()
    return None


def pointers(cache, name, text):
    """数据段里指向某段文字或某个地址的指针，用来查处理函数表"""
    start = image(cache, name)
    table = cache.table(start)
    targets = {int(text, 16)} if text.startswith('0x') else set(find(cache, b'\0' + text.encode() + b'\0'))
    targets = {t + (not text.startswith('0x')) for t in targets}
    for section, first, size in sections(cache, start):
        if section.startswith('__TEXT') or section.endswith('bss'):
            continue
        values = [pointer(cache, v) for v in array.array('Q', read(cache, first, size & ~7))]
        for i, value in enumerate(values):
            if value in targets:
                after = ', '.join(table.find(v) or f'{v - cache.base:#x}' for v in values[i + 1:i + 5])
                print(f'{first + 8 * i:#x}  {section}  {after}')


LOADS = {0xf9400000: 8, 0xb9400000: 4, 0xb9800000: 4, 0x39400000: 1}   # ldr x、ldr w、ldrsw、ldrb 的偏移单位


def callers(cache, name, where):
    """这个映像里直接调用（bl、b）某个函数的位置"""
    start = image(cache, name)
    table = cache.table(start)
    target = int(where, 16) if where.startswith('0x') else next(a for a, n in table.symbols if n == where)
    for section, first, size in sections(cache, start):
        if not section.endswith('__TEXT,__text'):
            continue
        for i, word in enumerate(array.array('I', read(cache, first, size & ~3))):
            if word & 0x7c000000 == 0x14000000:
                delta = (word & 0x3ffffff) - ((word & 0x2000000) << 1)
                if first + 4 * (i + delta) == target:
                    print(f'{first + 4 * i:#x}  {table.find(first + 4 * i)}')


def references(cache, start, targets):
    """代码里由 adrp 加 add/ldr 得到这些地址的位置"""
    for section, first, size in sections(cache, start):
        if not section.endswith(('__text', '__auth_stubs', '__objc_stubs')):
            continue
        code = array.array('I', read(cache, first, size & ~3))
        pages = {}
        for i, word in enumerate(code):
            if word & 0x9f000000 == 0x90000000:
                delta = (word >> 5 & 0x7ffff) << 2 | word >> 29 & 3
                delta -= (delta & 1 << 20) << 1
                pages[word & 31] = (i, ((first + 4 * i) >> 12) + delta << 12)
            elif word & 0xff800000 == 0x91000000 or word & 0xffc00000 in LOADS:
                page = pages.get(word >> 5 & 31)
                if page and i - page[0] < 24:
                    value = word >> 10 & 0xfff
                    value = value * LOADS[word & 0xffc00000] if word & 0xffc00000 in LOADS else value << (12 if word >> 22 & 1 else 0)
                    if page[1] + value in targets:
                        yield first + 4 * i


def uses(cache, name, text):
    start = image(cache, name)
    parts = list(sections(cache, start))
    targets = {int(text, 16)} if re.fullmatch('0x[0-9a-f]+', text) else set(find(cache, text.encode()))
    for section, first, size in parts:   # 指向它的 CFString
        if 'cfstring' in section or section.startswith(('__DATA', '__AUTH')):
            words = array.array('Q', read(cache, first, size & ~7))
            targets |= {first + 8 * i - 16 for i, w in enumerate(words) if pointer(cache, w) in targets}
    for at in references(cache, start, targets):
        print(f'{at:#x}  {cache.table(start).find(at)}')


def disassemble(cache, name, where, count):
    start = image(cache, name)
    table = cache.table(start)
    if re.fullmatch('0x[0-9a-f]+', where):
        address = int(where, 16)
    else:
        address = next((a for a, n in table.symbols if n == where), None) or sys.exit(f'没有函数 {where}')
    if not count:
        count = next((a - address for a in table.starts if a > address), 400) // 4
    with tempfile.TemporaryDirectory() as folder:
        folder = Path(folder)
        # 从页内相同的位置开始，adrp 的结果加上同一个页地址就对了
        words = struct.unpack(f'<{count}I', read(cache, address, 4 * count))
        (folder / 'code.S').write_text(f'.skip {address & 0xfff}\n' + ''.join(f'.inst {w:#x}\n' for w in words))
        subprocess.run(['clang', '--target=aarch64-linux-gnu', '-c', folder / 'code.S', '-o', folder / 'code.o'], check=True)
        lines = subprocess.run(['llvm-objdump', '-d', '--no-show-raw-insn', '--mattr=+all', f'--start-address={address & 0xfff:#x}', folder / 'code.o'],
                               check=True, capture_output=True, text=True).stdout.splitlines()
    pages, moved = {}, address & ~0xfff
    print(f'{table.find(address)}，{count} 条')
    for line in lines:
        m = re.match(r'\s*([0-9a-f]+):\s+(.*)', line)
        if not m:
            continue
        code, note = re.sub(r'\s*<[^>]*>', '', m[2]).replace('\t', ' '), ''
        if re.match(r'(adrp?|bl?|cbn?z|tbn?z|b\.\w+) ', code):   # 目标地址
            code = re.sub(r'(0x[0-9a-f]+)$', lambda x: f'{int(x[1], 16) + moved & (1 << 64) - 1:#x}', code)
        if n := re.match(r'adrp (x\d+), (0x[0-9a-f]+)', code):
            pages[n[1]] = int(n[2], 16)
        elif n := re.match(r'(add|ldr) x\d+, \[?(x\d+), #(0x[0-9a-f]+|\d+)\]?$', code):
            if n[2] in pages:
                note = literal(cache, pages[n[2]] + int(n[3], 0)) or f'{pages[n[2]] + int(n[3], 0):#x}'
        elif n := re.search(r'\b(?:bl?|cbn?z|tbn?z|b\.\w+)\b.*(0x[0-9a-f]+)$', code):
            target = int(n[1], 16)
            if not address <= target < address + 4 * count:
                note = cache.find(target) or ''
        print(f'  {int(m[1], 16) + moved:x}  {code}' + (f'    ; {note[:160]}' if note else ''))


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    cache, action, rest = Cache(Path(sys.argv[1])), sys.argv[2], sys.argv[3:]
    if action == 'find':
        for address in find(cache, rest[0].encode()):
            print(f'{address:#x}  {owner(cache, address)}')
    elif action == 'uses':
        uses(cache, *rest)
    elif action == 'calls':
        callers(cache, *rest)
    elif action == 'refs':
        pointers(cache, *rest)
    elif action == 'dis':
        disassemble(cache, rest[0], rest[1], int(rest[2]) if len(rest) > 2 else 0)
    elif action == 'names':
        for address, name in cache.table(image(cache, rest[0])).symbols:
            if re.search(rest[1], name):
                print(f'{address:#x}  {name}')
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main()
