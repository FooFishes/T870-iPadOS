// JPEG 由一段段内容组成：FF、种类、两个字节的长度（从高位开始，包括长度自己）、内容。FF D8 开头，FF DA 之后是画面数据，FF D9 结束。
// 来源：ITU-T T.81 附录 B
#include "Jpeg.h"

enum { START = 0xd8, END = 0xd9, SCAN = 0xda, APP1 = 0xe1, FRAME_FIRST = 0xc0, FRAME_LAST = 0xcf, HUFFMAN = 0xc4, EXTENSION = 0xc8, ARITHMETIC = 0xcc };

static bool contains_start(const uint8_t *data, size_t size) {
  for (size_t i = 0; i + 3 <= size; i++) if (data[i] == 0xff && data[i + 1] == START && data[i + 2] == 0xff) return true;
  return false;
}

bool jpeg_check(const uint8_t *data, size_t size, struct jpeg *out) {
  *out = (struct jpeg){0};
  if (size < 4 || data[0] != 0xff || data[1] != START) return false;
  size_t at = 2;
  while (at + 4 <= size && data[at] == 0xff) {
    const uint8_t kind = data[at + 1];
    const size_t length = (size_t)data[at + 2] << 8 | data[at + 3], content = at + 4, next = at + 2 + length;
    if (length < 2 || next > size) return false;
    if (kind == SCAN) {
      out->complete = out->width && size >= next + 2 && data[size - 2] == 0xff && data[size - 1] == END;
      return out->width != 0;
    }
    if (kind == APP1) out->thumbnail |= contains_start(data + content, next - content);
    if (kind >= FRAME_FIRST && kind <= FRAME_LAST && kind != HUFFMAN && kind != EXTENSION && kind != ARITHMETIC && length >= 7) {
      out->height = (uint32_t)data[content + 1] << 8 | data[content + 2];
      out->width = (uint32_t)data[content + 3] << 8 | data[content + 4];
    }
    at = next;
  }
  return false;
}
