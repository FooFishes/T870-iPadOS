#!/usr/bin/env python3
"""syslog.py 的测试：python3 syslog_test.py"""
import importlib.util
import struct
import unittest
from pathlib import Path

# 不能直接 import：Linux 的 Python 自带一个同名模块
spec = importlib.util.spec_from_file_location("ipados_syslog", Path(__file__).resolve().parent.parent / "syslog.py")
syslog = importlib.util.module_from_spec(spec)
spec.loader.exec_module(syslog)


def chunk(tag, body):
    return (struct.pack("<IIQ", tag, 0x11, len(body)) + body).ljust(16 + len(body) + 7 & ~7, b"\0")


class FileChunks(unittest.TestCase):
    def read(self, data):
        return list(syslog.file_chunks(data))

    def test_neighbours(self):
        self.assertEqual(self.read(chunk(0x1000, b"head") + chunk(0x600d, b"log")), [(0x1000, b"head"), (0x600d, b"log")])

    def test_hole_of_any_length(self):
        # 16 字节一步会错过 8 字节对齐的块
        for hole in (8, 16, 24, 4096, 65544):
            data = chunk(0x600b, b"names") + bytes(hole) + chunk(0x600d, b"log")
            self.assertEqual(self.read(data), [(0x600b, b"names"), (0x600d, b"log")], hole)

    def test_hole_starts_inside_a_chunk(self):
        # 前一块的开头没写进去，剩下的内容不能当成块
        data = chunk(0x600b, b"names") + bytes(64) + b"\xff" * 40 + chunk(0x600d, b"log")
        self.assertEqual(self.read(data)[-1], (0x600d, b"log"))
        self.assertEqual(len(self.read(data)), 2)

    def test_unwritten_end(self):
        self.assertEqual(self.read(chunk(0x600d, b"log") + bytes(100)), [(0x600d, b"log")])
        self.assertEqual(self.read(chunk(0x600d, b"x" * 64)[:40]), [])


class BootOrder(unittest.TestCase):
    def test_old_boot_seen_last(self):
        # 旧的一次开机只剩在最后读的文件里，也不能算成最近一次
        rows = [(b"new",), (b"new",), (b"old",)]
        self.assertEqual(syslog.boot_order(rows, {b"old": 0, b"gone": 0, b"new": 0}), {b"old": 0, b"new": 1})

    def test_boot_without_time(self):
        self.assertEqual(syslog.boot_order([(b"new",), (b"lost",)], {b"new": 0}), {b"lost": 0, b"new": 1})


class Names(unittest.TestCase):
    def test_same_number_for_program_and_shared_cache(self):
        reader = syslog.Reader(Path("missing"))
        self.assertIsInstance(reader.strings("0" * 32, True), syslog.SharedCache)
        self.assertEqual(reader.strings("0" * 32).name, "0" * 8)


if __name__ == "__main__":
    unittest.main()
