#!/usr/bin/env bash
# verify.c 的测试，由 run.sh 运行：编译本机的版本，核对普通文件
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
clang -nostdlib -static -ffreestanding -fuse-ld=lld -O2 -Wall -Wextra -Werror verify.c -o "$work/verify"
python3 - "$work" <<'P'
import random, subprocess, sys
from pathlib import Path
work, BLOCK = Path(sys.argv[1]), 4096
source, checks, failures = random.Random(870), 0, 0


def run(disk, blocks, data, runs, good, what):
    global checks, failures
    for name, content in (('disk', disk), ('data', data), ('runs', runs)):
        (work / name).write_bytes(content)
    result = subprocess.run([work / 'verify', work / 'disk', str(blocks), work / 'data', work / 'runs'], capture_output=True, text=True)
    checks += 1
    if (result.returncode == 0) != good or good and result.stdout != '相符\n':
        failures += 1
        print(f'失败：{what}：返回 {result.returncode} {result.stdout.strip()}')


def build(blocks, runs):
    disk = bytearray(blocks * BLOCK)
    for start, count in runs:
        disk[start * BLOCK:(start + count) * BLOCK] = source.randbytes(count * BLOCK)
    return disk, b''.join(bytes(disk[s * BLOCK:(s + c) * BLOCK]) for s, c in runs), ''.join(f'{s} {c}\n' for s, c in runs).encode()


for blocks, runs in ((1, []), (5, [(0, 5)]), (600, [(1, 2), (255, 2), (300, 300)]), (1000, [(3, 700), (900, 1)]), (513, [(512, 1)]), (3000, [(n * 2, 1) for n in range(1400)])):
    disk, data, text = build(blocks, runs)
    run(disk, blocks, data, text, True, f'{blocks} 块 {len(runs)} 段')
    run(disk + b'old' * 5000, blocks, data, text, True, '分区比容器大')
    for _ in range(12):
        damaged = bytearray(disk)
        at = source.randrange(len(disk))
        damaged[at] ^= 1 << source.randrange(8)
        run(damaged, blocks, data, text, False, f'{blocks} 块，第 {at} 字节不同')
    run(disk[:-1], blocks, data, text, False, '分区读不满')
    run(disk, blocks + 1, data, text, False, '分区少一块')
    run(disk, blocks, data + b'x', text, False, 'data.bin 多一个字节')
    if runs:
        run(disk, blocks, data[:-1], text, False, 'data.bin 少一个字节')
        run(disk, blocks, data, text[:-1], False, 'runs 不完整')
        run(disk, blocks, data[:-BLOCK * runs[-1][1]], b''.join(text.splitlines(True)[:-1]), False, '少了一段')
disk, data, text = build(100, [(10, 5), (20, 5)])
for bad in (b'20 5\n10 5\n', b'10 5\n12 5\n', b'10 5\n98 5\n', b'10 5\n20 0\n', b'10\n20\n', b'10 5 20 5\n', b'x', b'99999999999999999999 1\n'):
    run(disk, 100, data, bad, False, f'runs 是 {bad}')
print(f'verify.c：{checks} 项，{failures} 项失败')
sys.exit(failures != 0)
P
