#!/usr/bin/env python3
"""从自己的原厂固件里取出 UEFI 驱动。

用法：extract-dxe.py <原厂固件.zip> <输出目录>

依次打开 BL 包、xbl.elf.lz4、固件卷和压缩段，每个 FFS 文件存成一个目录：
PE32、DEPEX 和原始段分别保存，并写出 index.json。输出含三星和高通的二进制文件，不得提交。
"""
import json
import lzma
import struct
import sys
import tarfile
import uuid
import zipfile
import zlib
from pathlib import Path

DECODERS = {
    uuid.UUID("ee4e5898-3914-4259-9d6e-dc7bd79403cf"): lambda b: lzma.decompress(b, lzma.FORMAT_ALONE),
    uuid.UUID("1d301fe9-be79-4353-91c2-d23bc959ae0c"): lambda b: zlib.decompressobj(31).decompress(b),  # gzip
}
SECTION = {0x10: "pe32", 0x11: "pic", 0x12: "te", 0x13: "depex", 0x19: "raw"}
FILE_TYPE = {3: "SEC", 4: "PEI_CORE", 5: "DXE_CORE", 6: "PEIM", 7: "DRIVER", 9: "APPLICATION", 11: "FV", 2: "FREEFORM", 1: "RAW"}


def unlz4(b):
    """解开 LZ4 帧。固件里的文件只有几 MB，不值得为此增加依赖。"""
    if b[:4] != b"\x04\x22\x4d\x18":
        raise ValueError("不是 LZ4 帧")
    flags, o, out = b[4], 6, bytearray()
    o += (8 if flags & 8 else 0) + (4 if flags & 1 else 0) + 1
    while (size := struct.unpack_from("<I", b, o)[0]) != 0:
        o, raw, size = o + 4, size >> 31, size & 0x7FFFFFFF
        block, p = b[o : o + size], 0
        o += size + (4 if flags & 16 else 0)
        if raw:
            out += block
            continue
        while p < len(block):
            token = block[p]
            p, count = p + 1, token >> 4
            if count == 15:
                while True:
                    count, p = count + block[p], p + 1
                    if block[p - 1] != 255:
                        break
            out += block[p : p + count]
            p += count
            if p >= len(block):
                break
            back, count = block[p] | block[p + 1] << 8, token & 15
            p += 2
            if count == 15:
                while True:
                    count, p = count + block[p], p + 1
                    if block[p - 1] != 255:
                        break
            count += 4
            while count:
                chunk = out[-back:][:count] if back >= count else out[-back:]
                out += chunk
                count -= len(chunk)
    if flags & 8 and struct.unpack_from("<Q", b, 6)[0] != len(out):
        raise ValueError("LZ4 解压后的长度不符")
    return bytes(out)


def u24(b, o):
    return int.from_bytes(b[o : o + 3], "little")


def sections(b):
    o = 0
    while o + 4 <= len(b):
        size, kind, head = u24(b, o), b[o + 3], 4
        if size == 0xFFFFFF:
            size, head = struct.unpack_from("<I", b, o + 4)[0], 8
        if size < head or o + size > len(b):
            return
        yield kind, b[o + head : o + size], b[o : o + size], head
        o = (o + size + 3) & ~3


def volumes(b):
    """固件卷头的签名在偏移 40，长度在偏移 32。"""
    o = 0
    while (p := b.find(b"_FVH", o)) >= 0:
        start = p - 40
        size, head = struct.unpack_from("<Q", b, start + 32)[0], struct.unpack_from("<H", b, start + 48)[0]
        if start < 0 or not head < size <= len(b) - start or sum(struct.unpack_from(f"<{head // 2}H", b, start)) & 0xFFFF:
            o = p + 4
            continue
        yield b[start : start + size], head
        o = start + size


class Extractor:
    def __init__(self, out):
        self.out, self.index = out, []

    def walk_volume(self, fv, head, where):
        ext = struct.unpack_from("<H", fv, 52)[0]
        o = (ext + struct.unpack_from("<I", fv, ext + 16)[0] + 7) & ~7 if ext else head
        while o + 24 <= len(fv):
            if fv[o : o + 24] == b"\xff" * 24:
                return
            size, hsize = u24(fv, o + 20), 24
            if fv[o + 19] & 1:
                size, hsize = struct.unpack_from("<Q", fv, o + 24)[0], 32
            if size < hsize or o + size > len(fv):
                raise ValueError(f"{where} 偏移 {o:#x} 的文件长度不对")
            if fv[o + 18] != 0xF0:
                self.file(uuid.UUID(bytes_le=fv[o : o + 16]), fv[o + 18], fv[o + hsize : o + size], where)
            o = (o + size + 7) & ~7

    def file(self, guid, kind, body, where):
        entry = {"guid": str(guid), "type": FILE_TYPE.get(kind, hex(kind)), "in": where, "name": None, "parts": []}
        parts = []
        if kind == 1:
            parts.append(("raw", body))
        else:
            self.collect(sections(body), entry, parts, where)
        if not parts:
            return
        folder = self.out / (entry["name"] or str(guid)).replace("/", "_")
        folder.mkdir(parents=True, exist_ok=True)
        for i, (suffix, data) in enumerate(parts):
            name = f"{i}.{suffix}" if suffix == "raw" else f"{folder.name}.{suffix}"
            (folder / name).write_bytes(data)
            entry["parts"].append({"file": name, "bytes": len(data)})
        self.index.append(entry)

    def collect(self, items, entry, parts, where):
        for kind, body, whole, _ in items:
            if kind == 0x02:  # GUID 定义的段：长度头之后是 GUID、数据偏移、属性
                guid, offset = uuid.UUID(bytes_le=body[:16]), struct.unpack_from("<H", body, 16)[0]
                if guid not in DECODERS:
                    raise ValueError(f"不认识的压缩段 {guid}")
                self.collect(sections(DECODERS[guid](whole[offset:])), entry, parts, where)
            elif kind == 0x17:
                for fv, head in volumes(body):
                    self.walk_volume(fv, head, f"{where}/{entry['guid'][:8]}")
            elif kind == 0x15:
                entry["name"] = body.decode("utf-16-le").split("\0")[0]
            elif kind in SECTION:
                parts.append((SECTION[kind], body))


def main():
    archive, out = Path(sys.argv[1]), Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    work = Extractor(out)
    with zipfile.ZipFile(archive) as z:
        name = next(n for n in z.namelist() if n.startswith("BL_"))
        with tarfile.open(fileobj=z.open(name), mode="r|") as tar:
            for member in tar:
                if member.name not in ("xbl.elf.lz4", "abl.elf.lz4", "quest.fv.lz4", "testvector.fv.lz4"):
                    continue
                data = unlz4(tar.extractfile(member).read())
                found = 0
                for fv, head in volumes(data):
                    found += 1
                    work.walk_volume(fv, head, member.name.removesuffix(".lz4"))
                print(f"{member.name}: {len(data)} 字节，{found} 个固件卷")
    (out / "index.json").write_text(json.dumps(work.index, indent=1, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"共 {len(work.index)} 个文件 -> {out}")


if __name__ == "__main__":
    main()
