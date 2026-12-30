// 二进制 plist：开头 8 个字节 "bplist00"，然后是各个对象，再是一张表（每个对象的位置），最后 32 个字节说明表在哪里、编号占几个字节。
// 字典里只有对象的编号。所以增加一项时不用移动旧的内容：把新的键、值和字典接在后面，再写一张新表。旧的字典留在文件里，没有人引用它。
// 格式的来源：CoreFoundation 公开源码 CFBinaryPList.c 开头的说明
#include "Settings.h"

enum { TRAILER = 32, MOST = 4096 };            // MOST：对象再多就不处理，相机的设置只有一百多个

static uint64_t number(const uint8_t *at, size_t bytes) {
  uint64_t value = 0;
  while (bytes--) value = value << 8 | *at++;
  return value;
}

static void put(uint8_t *at, size_t bytes, uint64_t value) {
  while (bytes--) { at[bytes] = (uint8_t)value; value >>= 8; }
}

struct file { uint8_t *data; size_t end, offset_bytes, id_bytes, count, top, table; };

static size_t place(const struct file *f, size_t object) {
  const uint64_t at = object < f->count ? number(f->data + f->table + object * f->offset_bytes, f->offset_bytes) : 0;
  return at >= 8 && at < f->table ? (size_t)at : 0;
}

// 对象开头的一个字节：高 4 位是种类，低 4 位是个数；15 表示个数写在后面的一个整数里。返回内容的位置，0 表示不对
static size_t open_object(const struct file *f, size_t at, uint8_t kind, size_t *count) {
  if (!at || f->data[at] >> 4 != kind) return 0;
  *count = f->data[at++] & 15;
  if (*count < 15) return at;
  if (at >= f->table || f->data[at] >> 4 != 1) return 0;
  const size_t bytes = (size_t)1 << (f->data[at] & 15);
  if (bytes > 4 || at + 1 + bytes > f->table) return 0;
  *count = (size_t)number(f->data + at + 1, bytes);
  return at + 1 + bytes;
}

static bool is_key(const struct file *f, size_t object, const char *key, size_t length) {
  size_t count, at = open_object(f, place(f, object), 5, &count);
  if (!at || count != length || length > f->table - at) return false;
  while (length--) if (f->data[at + length] != (uint8_t)key[length]) return false;
  return true;
}

size_t settings_put(uint8_t *data, size_t size, size_t room, const char *key, uint8_t value) {
  static const char magic[] = "bplist00";
  size_t length = 0;
  while (key[length]) length++;
  if (size < 8 + TRAILER || size > room || value > 127 || !length || length > 255) return 0;
  for (size_t i = 0; i < 8; i++) if (data[i] != (uint8_t)magic[i]) return 0;
  const uint8_t *trailer = data + size - TRAILER;
  const uint64_t count = number(trailer + 8, 8), top = number(trailer + 16, 8), table = number(trailer + 24, 8);
  struct file f = {data, size - TRAILER, trailer[6], trailer[7], (size_t)count, (size_t)top, (size_t)table};
  if (!f.offset_bytes || f.offset_bytes > 4 || !f.id_bytes || f.id_bytes > 2 || !count || count > MOST || top >= count || table < 9 || table > f.end ||
      count * f.offset_bytes > f.end - table) return 0;

  size_t entries, ids = open_object(&f, place(&f, f.top), 13, &entries);
  if (!ids || entries > MOST || 2 * entries * f.id_bytes > f.table - ids) return 0;
  size_t found = 0;
  while (found < entries && !is_key(&f, (size_t)number(data + ids + found * f.id_bytes, f.id_bytes), key, length)) found++;
  const bool present = found < entries;
  if (present) {
    const size_t old = place(&f, (size_t)number(data + ids + (entries + found) * f.id_bytes, f.id_bytes));
    if (old && old + 1 < f.table && data[old] == 0x10 && data[old + 1] == value) return size;
  }

  // 新的内容：值、（没有这个键时）键、字典。字典沿用原来的编号，另外两个的编号接在最后
  const size_t added = present ? 1 : 2, objects = f.count + added, total = entries + !present;
  const size_t value_at = f.table, key_at = value_at + 2, dictionary_at = key_at + (present ? 0 : 3 + length);
  const size_t table_at = dictionary_at + 4 + 2 * total * f.id_bytes, new_size = table_at + objects * 4 + TRAILER;
  if (new_size > room || (objects - 1) >> 8 * f.id_bytes) return 0;
  // 新内容会盖住旧表和旧的结尾，所以先把旧表搬到新的位置，每个位置改用 4 个字节。新表总在旧表后面，从最后一个开始搬不会互相覆盖
  for (size_t i = f.count; i--;) {
    const uint64_t at = number(data + f.table + i * f.offset_bytes, f.offset_bytes);
    put(data + table_at + i * 4, 4, i == f.top ? dictionary_at : at);
  }
  put(data + table_at + f.count * 4, 4, value_at);
  data[value_at] = 0x10;
  data[value_at + 1] = value;
  if (!present) {
    put(data + table_at + (f.count + 1) * 4, 4, key_at);
    data[key_at] = 0x5f;
    data[key_at + 1] = 0x10;
    data[key_at + 2] = (uint8_t)length;
    for (size_t i = 0; i < length; i++) data[key_at + 3 + i] = (uint8_t)key[i];
  }
  data[dictionary_at] = 0xdf;
  data[dictionary_at + 1] = 0x11;
  put(data + dictionary_at + 2, 2, total);
  uint8_t *out = data + dictionary_at + 4;
  for (size_t i = 0; i < 2 * total; i++, out += f.id_bytes) {
    const size_t entry = i % total;
    const bool is_value = i >= total;
    const size_t id = entry == entries ? f.count + !is_value : is_value && present && entry == found ? f.count
                                       : (size_t)number(data + ids + (is_value ? entries + entry : entry) * f.id_bytes, f.id_bytes);
    put(out, f.id_bytes, id);
  }
  uint8_t *end = data + table_at + objects * 4;
  for (size_t i = 0; i < 6; i++) end[i] = 0;
  end[6] = 4;
  end[7] = (uint8_t)f.id_bytes;
  put(end + 8, 8, objects);
  put(end + 16, 8, f.top);
  put(end + 24, 8, table_at);
  return new_size;
}
