"""给 Mach-O 文件加临时签名：每一页的摘要，没有证书。内核按摘要的摘要（CDHash）认可它，格式见苹果公开的 cs_blobs.h。"""
import hashlib
import struct
import sys

PAGE = 16384                                                   # 与内核的页大小一致
CODE_SIGNATURE, SEGMENT, MAIN = 0x1d, 0x19, 0x80000028


def commands(data):
    at = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        command, size = struct.unpack_from('<2I', data, at)
        yield command, at, size
        at += size


def der(tag, body):
    size = len(body)
    return bytes([tag]) + (bytes([size]) if size < 128 else bytes([0x80 | (size.bit_length() + 7) // 8]) + size.to_bytes((size.bit_length() + 7) // 8, 'big')) + body


def der_value(value):
    if value is True:
        return der(1, b'\xff')
    if isinstance(value, str):
        return der(0x0c, value.encode())
    if isinstance(value, list):
        return der(0x30, b''.join(der_value(v) for v in value))
    if isinstance(value, dict):
        return der(0xb0, b''.join(der(0x30, der_value(k) + der_value(value[k])) for k in sorted(value)))
    raise TypeError(value)


def blob(magic, body):
    return struct.pack('>2I', magic, 8 + len(body)) + body


def entitlement_blobs(entitlements):
    """同一份权限有两种写法，内核用第二种，部分系统程序读第一种。"""
    import plistlib
    return {5: blob(0xfade7171, plistlib.dumps(entitlements)), 7: blob(0xfade7172, der(0x70, der(2, b'\x01') + der_value(entitlements)))}


def sign(data, identifier, entitlements=None):
    """返回 (文件内容, CDHash)。签名放在 __LINKEDIT 的末尾，由新加的 LC_CODE_SIGNATURE 指出位置。"""
    data = bytearray(data)
    kinds = [command for command, _, _ in commands(data)]
    if CODE_SIGNATURE in kinds:
        sys.exit('已经有签名')
    segments = {bytes(data[at + 8:at + 24]).rstrip(b'\0'): at for command, at, _ in commands(data) if command == SEGMENT}
    count, total = struct.unpack_from('<2I', data, 16)
    text, link = segments[b'__TEXT'], segments[b'__LINKEDIT']
    first = min(struct.unpack_from('<I', data, text + 72 + 80 * i + 48)[0] for i in range(struct.unpack_from('<I', data, text + 64)[0]))
    end = 32 + total
    if end + 16 > first or any(data[end:end + 16]):
        sys.exit('文件头没有位置放签名的说明')
    data += bytes(-len(data) % 16)
    limit = len(data)
    pages = -(-limit // PAGE)
    name = identifier.encode() + b'\0'
    extra = entitlement_blobs(entitlements) if entitlements else {}
    special = max(extra, default=0)
    # CodeDirectory 第 0x20400 版：头 88 字节，名字，倒序的附加内容摘要，然后每页一个 SHA-256
    hashes = 88 + len(name) + 32 * special
    length = hashes + 32 * pages
    blobs = 12 + 8 * (1 + len(extra)) + length + sum(len(b) for b in extra.values())
    size = blobs + -blobs % 16
    struct.pack_into('<4I', data, end, CODE_SIGNATURE, 16, limit, size)
    struct.pack_into('<2I', data, 16, count + 1, total + 16)
    memory = limit + size - struct.unpack_from('<Q', data, link + 40)[0]
    struct.pack_into('<Q', data, link + 32, memory + -memory % PAGE)
    struct.pack_into('<Q', data, link + 48, memory)
    text_offset, text_size = struct.unpack_from('<2Q', data, text + 40)
    directory = struct.pack('>9I4BI', 0xfade0c02, length, 0x20400, 2, hashes, 88, special, pages, limit, 32, 2, 0, PAGE.bit_length() - 1, 0)
    directory += struct.pack('>IIIQQQQ', 0, 0, 0, 0, text_offset, text_size, 1 if MAIN in kinds else 0)
    assert len(directory) == 88
    directory += name + b''.join(hashlib.sha256(extra[slot]).digest() if slot in extra else bytes(32) for slot in range(special, 0, -1))
    directory += b''.join(hashlib.sha256(data[i * PAGE:min((i + 1) * PAGE, limit)]).digest() for i in range(pages))
    index, body = [], b''
    for slot, content in [(0, directory), *sorted(extra.items())]:
        index.append(struct.pack('>2I', slot, 12 + 8 * (1 + len(extra)) + len(body)))
        body += content
    signature = struct.pack('>3I', 0xfade0cc0, blobs, len(index)) + b''.join(index) + body
    return bytes(data) + signature + bytes(size - blobs), hashlib.sha256(directory).digest()[:20]


def trust_list(hashes):
    """第 2 版信任列表，格式同 src/metal/trust.py。"""
    entries = b''.join(h + bytes([2, 0, 0, 0]) for h in sorted(set(hashes)))
    return struct.pack('<I16sI', 2, hashlib.sha256(entries).digest()[:16], len(entries) // 24) + entries
