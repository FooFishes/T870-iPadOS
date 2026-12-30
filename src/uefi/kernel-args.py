#!/usr/bin/env python3
"""合并、检查内核启动参数，由 build.sh 调用。

  kernel-args.py merge <board.toml> '"参数", "参数=值", …'   把默认的测试参数换成给出的这些，直接改写文件
  kernel-args.py check <board.toml 或 payload.json>        检查并打印整行参数

同名的参数后面的代替前面的，其余的内容和顺序不变。参数名是等号之前的部分，-v 这类没有等号的就是它自己。
内核对重复的“名称=值”取最后一个，对重复的 -v 这类取第一个，所以代替之后含义不变，只是不再靠内核的规则。
"""
import json
import re
import sys
import tomllib
from pathlib import Path

LIMIT = 1024          # 引导程序的缓冲区，含结尾的 0
TEST = ['ps-hold=0xc264000', 'autoreset=60', 'gts7l-pmgr=1', 'gts7l-ufs=1']   # board.toml 末尾的默认测试参数
LINE = re.compile(r'^kernel_args = \[.*\]$', re.M)
name = lambda argument: argument.split('=', 1)[0]


def merge(arguments):
    """同名的只留最后一个，留在它自己的位置。"""
    last = {name(a): i for i, a in enumerate(arguments)}
    for i, a in enumerate(arguments):
        if last[name(a)] != i:
            print(f'内核参数 {a} 由后面的 {arguments[last[name(a)]]} 代替', file=sys.stderr)
    return [a for i, a in enumerate(arguments) if last[name(a)] == i]


def check(arguments):
    seen = {}
    for a in arguments:
        if not isinstance(a, str) or not re.fullmatch(r'[\x21-\x7e]+', a) or '*' in a or '"' in a or '\\' in a or not name(a):
            sys.exit(f'不能用的内核参数：{a!r}')
        if name(a) in seen:
            sys.exit(f'内核参数重复或冲突：{seen[name(a)]} 和 {a}')
        seen[name(a)] = a
    line = ' '.join(arguments)
    if len(line) >= LIMIT:
        sys.exit(f'内核参数一共 {len(line)} 字节，最多 {LIMIT - 1}')
    return line


def main(action, path, given=None):
    path = Path(path)
    text = path.read_text(encoding='utf-8')
    if path.suffix == '.json':
        return print(check(json.loads(text)['kernel_args'].split(' ')))
    arguments = tomllib.loads(text)['payload']['kernel_args']
    if action == 'check':
        return print(check(arguments))
    try:
        new = tomllib.loads(f'a = [{given}]')['a']
    except tomllib.TOMLDecodeError as error:
        sys.exit(f'内核参数的写法是 \'"参数=值", "参数=值"\'：{error}')
    at = next((i for i in range(len(arguments)) if arguments[i:i + len(TEST)] == TEST), None)
    if at is None or len(LINE.findall(text)) != 1:
        sys.exit(f'{path} 里找不到默认的测试参数，或者 kernel_args 不在一行里')
    arguments = merge(arguments[:at] + new + arguments[at + len(TEST):])
    check(arguments)
    text = LINE.sub(lambda _: 'kernel_args = ' + json.dumps(arguments), text)
    if tomllib.loads(text)['payload']['kernel_args'] != arguments:
        sys.exit(f'{path} 改写后不对')
    path.write_text(text, encoding='utf-8', newline='\n')


if __name__ == '__main__':
    if (len(sys.argv), sys.argv[1:2]) not in ((3, ['check']), (4, ['merge'])):
        sys.exit(__doc__)
    main(*sys.argv[1:])
