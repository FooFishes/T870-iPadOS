#!/usr/bin/env python3
"""检查 ../plugin/Jpeg.c：用拼出来的文件，不需要真的照片。损坏的文件不能越界访问。"""
import ctypes
import random
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent


class Jpeg(ctypes.Structure):
    _fields_ = [('width', ctypes.c_uint32), ('height', ctypes.c_uint32), ('thumbnail', ctypes.c_bool), ('complete', ctypes.c_bool)]


def build(folder):
    library = Path(folder) / 'jpeg.so'
    subprocess.run(['gcc', '-shared', '-fPIC', '-O2', '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined', '-fno-sanitize-recover', '-o', library, HERE.parent / 'plugin/Jpeg.c'], check=True)
    check = ctypes.CDLL(str(library)).jpeg_check
    check.restype, check.argtypes = ctypes.c_bool, [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
    return check


def part(kind, content):
    return bytes([0xff, kind]) + struct.pack('>H', len(content) + 2) + content


def picture(width, height, exif=None, frame=0xc0, end=b'\xff\xd9'):
    size = part(frame, struct.pack('>BHHB', 8, height, width, 3) + bytes(9))
    return b'\xff\xd8' + (part(0xe1, exif) if exif else b'') + part(0xdb, bytes(65)) + size + part(0xc4, bytes(30)) + part(0xda, bytes(10)) + b'\x12\x34\xff\x00\x56' + end


def main():
    with tempfile.TemporaryDirectory() as folder:
        check = build(folder)

        def run(data):
            # 复制到正好这么大的内存里，结尾之后是不允许读的一页
            import mmap
            page = mmap.PAGESIZE
            space = (len(data) + page - 1) // page * page
            area = mmap.mmap(-1, space + page)
            address = ctypes.addressof(ctypes.c_char.from_buffer(area))
            assert not ctypes.CDLL(None, use_errno=True).mprotect(ctypes.c_void_p(address + space), page, 0)
            ctypes.memmove(address + space - len(data), data, len(data))
            out = Jpeg()
            good = check(address + space - len(data), len(data), ctypes.byref(out))
            assert not ctypes.CDLL(None).mprotect(ctypes.c_void_p(address + space), page, 3)
            return good, out.width, out.height, out.thumbnail, out.complete

        small = picture(160, 120)
        assert run(picture(1920, 1440, b'Exif\0\0' + small)) == (True, 1920, 1440, True, True)
        assert run(picture(1920, 1440, b'Exif\0\0' + bytes(40))) == (True, 1920, 1440, False, True)
        assert run(picture(4032, 3024, frame=0xc2)) == (True, 4032, 3024, False, True)
        assert run(picture(1920, 1440, end=b'')) == (True, 1920, 1440, False, False)          # 没有写完
        assert run(picture(1920, 1440, end=b'\xff\xd9\0\0')) == (True, 1920, 1440, False, False)
        assert run(small)[0] and not run(small[:60])[0]
        for bad in (b'', b'\xff\xd8', b'\xff\xd8\xff\xd9', b'\0\0\0\x18ftypheic' + bytes(40)):
            assert not run(bad)[0], bad
        random.seed(1)
        good = picture(1920, 1440, b'Exif\0\0' + small)
        for _ in range(20000):
            data = bytearray(good[:random.randint(0, len(good))])
            for _ in range(random.randint(0, 3)):
                if data:
                    data[random.randrange(len(data))] = random.randrange(256)
            run(bytes(data))
        print('all checks passed')


if __name__ == '__main__':
    sys.exit(main())
