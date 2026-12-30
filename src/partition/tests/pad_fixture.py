"""on_pad_test.sh 用的小磁盘和方案：pad_fixture.py <目录>。分区表是现做的，不用 plan.py 的代码。

磁盘 4700 块，userdata 从第 512 块起占 4183 块，文件系统 4179 块。方案 plan 把 userdata 缩小到 1024 块，other 缩小到 1536 块。
bad-<说明> 里是两份校验和正确、但不该写入的分区表。
"""
import struct
import sys
import uuid
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from plan_test import BLOCK, LINUX, crc_header  # noqa: E402

BLOCKS, USER, OLD, FILESYSTEM, SEGMENT = 4700, 512, 4183, 4179, 512
LAST = BLOCKS - 1
NEW = ('ipados-os', 'ipados-systemos', 'ipados-hashes', 'ipados-data')


def entry(name, first, last):
    kind = uuid.uuid5(uuid.NAMESPACE_DNS, name).bytes_le
    return LINUX.bytes_le + kind + struct.pack('<QQQ', first, last, 0) + name.encode('utf-16-le').ljust(72, b'\0')


def write(folder, when, spans):
    folder.mkdir(exist_ok=True)
    table = b''.join(entry(*span) for span in spans).ljust(4 * BLOCK, b'\0')
    (folder / f'primary.{when}').write_bytes(b'\xAA' * BLOCK + crc_header(1, LAST, 2, table, 6, LAST - 5) + table)
    (folder / f'backup.{when}').write_bytes(table + crc_header(LAST, 1, LAST - 4, table, 6, LAST - 5))


def superblock(blocks):
    body = bytearray(3072)
    struct.pack_into('<I', body, 0, 0xF2F52010)
    struct.pack_into('<Q', body, 36, blocks)
    return (bytes(1024) + body) * 2


def layout(limit):
    """userdata 缩小到 limit 块：前三个新分区各一段，最后一个到第 4607 块。"""
    at = USER + limit
    ends = [at + SEGMENT, at + 2 * SEGMENT, at + 3 * SEGMENT, 4608]
    return [('boot', 256, 511), ('userdata', USER, at - 1), *((name, a, b - 1) for name, a, b in zip(NEW, [at, *ends], ends))]


def main(root):
    before = [('boot', 256, 511), ('userdata', USER, USER + OLD - 1)]
    for name, limit in (('plan', 1024), ('other', 1536)):
        folder = root / name
        write(folder, 'before', before)
        write(folder, 'after', layout(limit))
        (folder / 'super.before').write_bytes(superblock(FILESYSTEM))
        request = (limit - FILESYSTEM % SEGMENT) // SEGMENT * SEGMENT
        values = dict(DISK_BYTES=BLOCKS * BLOCK, BACKUP_AT=LAST - 4, USER_AT=USER, USER_BYTES=OLD * BLOCK, LIMIT=limit, FILESYSTEM=FILESYSTEM,
                      REQUEST=request, EXPECTED=FILESYSTEM - (FILESYSTEM - request) // SEGMENT * SEGMENT)
        (folder / 'plan.env').write_text(''.join(f'{k}={v}\n' for k, v in values.items()), newline='\n')

    boot, user, *new = layout(1024)
    changed = lambda i, first, last: [boot, user, *(new[:i] + [(new[i][0], new[i][1] + first, new[i][2] + last)] + new[i + 1:])]
    bad = {
        'userdata 多一块': [boot, (*user[:2], user[2] + 1), *new],
        'userdata 少一块': [boot, (*user[:2], user[2] - 1), *new],
        'userdata 的起点变了': [boot, (user[0], user[1] + 1, user[2]), *new],
        '第一个新分区早一块开始': changed(0, -1, 0),
        '第一个新分区晚一块开始': changed(0, 1, 0),
        '中间差一块': changed(1, 0, -1),
        '超出可用范围': changed(3, 0, LAST - 4 - new[3][2]),
        '改动了别的分区': [('boot', 256, 510), user, *new],
        '少一个新分区': [boot, user, *new[:3]],
        '多一个新分区': [boot, user, *new, ('more', 4608, 4620)],
        '顺序不同': [boot, user, new[1], new[0], *new[2:]],
    }
    for name, spans in bad.items():
        write(root / f'bad-{name}', 'after', spans)

    plan = root / 'plan'
    disk = bytearray(BLOCKS * BLOCK)
    disk[:6 * BLOCK], disk[-5 * BLOCK:] = (plan / 'primary.before').read_bytes(), (plan / 'backup.before').read_bytes()
    for path, data in ((root / 'disk', disk), (root / 'user', superblock(595).ljust(OLD * BLOCK, b'\0'))):
        with open(path, 'wb') as f:             # 留出空洞，复制和比较都快
            for at in range(0, len(data), BLOCK):
                if any(data[at:at + BLOCK]):
                    f.seek(at)
                    f.write(data[at:at + BLOCK])
            f.truncate(len(data))


main(Path(sys.argv[1]))
