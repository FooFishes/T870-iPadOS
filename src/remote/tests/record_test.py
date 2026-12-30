#!/usr/bin/env python3
"""record.py 整理重启记录的部分。"""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import record

SIZE = record.BLOCK * record.COUNT


def area(first, second=b''):
    return first.ljust(SIZE // 2, b'\n') + second.ljust(SIZE // 2, b'\n') if second else first.ljust(SIZE, b'\n')


class Arrange(unittest.TestCase):
    def test_one(self):
        self.assertEqual(record.arrange(area(b'restart type 1\nlog')), b'restart type 1\nlog\n')
        self.assertEqual(record.arrange(area(b'no record, boot 12')), b'no record, boot 12\n')
        full = b'restart type 1\n' + b'0123456789abcde\n' * (SIZE // 16)
        self.assertEqual(record.arrange(full[:SIZE]), full[:SIZE].rstrip(b'\n') + b'\n')

    def test_newer_comes_first(self):
        text = record.arrange(area(b'restart type 1 after 9 s\nold', b'later restart type 3 after 5 s\nnew'))
        self.assertTrue(text.startswith(b'restart type 3 after 5 s\nnew\n----'))
        self.assertTrue(text.endswith(b'restart type 1 after 9 s\nold\n'))

    def test_last_start_left_nothing(self):
        text = record.arrange(area(b'restart type 1 after 9 s\nold', b'no record, boot 34'))
        self.assertTrue(text.startswith(b'no record, boot 34\n'))
        self.assertIn(b'restart type 1 after 9 s\nold', text)


if __name__ == '__main__':
    unittest.main()
