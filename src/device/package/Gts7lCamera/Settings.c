// 二进制 plist：开头 8 个字节 "bplist00"，然后是各个对象，再是一张表（每个对象的位置），最后 32 个字节说明表在哪里、编号占几个字节。
// 数组、集合和字典里只有对象的编号。所以增加一项时不用移动旧的内容：把新的键、值和字典接在后面，再写一张新表。
// 旧的字典留在文件里，没有人引用它。编号原来只占一个字节而新的编号超过 255 时，其他数组和字典也要各写一份两个字节的。
// 格式的来源：CoreFoundation 公开源码 CFBinaryPList.c 开头的说明
#include "Settings.h"

enum { TRAILER = 32 };                         // 编号最多占两个字节，所以最多 65536 个对象。相机的设置只有一百多个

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

// 键存成 ASCII（种类 5），或者每个字符两个字节的 UTF-16（种类 6）
static bool matches(const struct file *f, size_t position, const char *key, size_t length) {
  const size_t wide = position && f->data[position] >> 4 == 6;
  size_t count, at = open_object(f, position, wide ? 6 : 5, &count);
  if (!at || count != length || length << wide > f->table - at) return false;
  while (length--) if (number(f->data + at + (length << wide), 1 + wide) != (uint8_t)key[length]) return false;
  return true;
}

// 装着编号的对象：数组（10）、两种集合（11、12）和字典（13，键和值各一半）。返回编号的位置，refs 是编号的个数；其他种类返回 0
static size_t open_container(const struct file *f, size_t at, size_t *refs) {
  const uint8_t kind = at ? f->data[at] >> 4 : 0;
  *refs = 0;
  if (kind < 10 || kind > 13) return 0;
  const size_t ids = open_object(f, at, kind, refs);
  if (kind == 13) *refs *= 2;
  return ids && *refs <= (f->table - ids) / f->id_bytes ? ids : 0;
}

static size_t header(uint8_t *at, uint8_t kind, size_t count) {
  at[0] = (uint8_t)(kind << 4 | 15);
  at[1] = 0x11;
  put(at + 2, 2, count);
  return 4;
}

static size_t length_of(const char *key) {
  size_t length = 0;
  while (key[length]) length++;
  return length;
}

// 打开文件和最外层的字典。返回字典里编号的位置，entries 是有几项；0 表示格式不认识
static size_t open_file(uint8_t *data, size_t size, struct file *f, size_t *entries) {
  static const char magic[] = "bplist00";
  if (size < 8 + TRAILER) return 0;
  for (size_t i = 0; i < 8; i++) if (data[i] != (uint8_t)magic[i]) return 0;
  const uint8_t *trailer = data + size - TRAILER;
  const uint64_t count = number(trailer + 8, 8), top = number(trailer + 16, 8), table = number(trailer + 24, 8);
  *f = (struct file){data, size - TRAILER, trailer[6], trailer[7], (size_t)count, (size_t)top, (size_t)table};
  if (!f->offset_bytes || f->offset_bytes > 4 || !f->id_bytes || f->id_bytes > 2 || !count || count > 0x10000 || top >= count || table < 9 || table > f->end ||
      count * f->offset_bytes > f->end - table) return 0;
  size_t refs;
  const size_t at = place(f, f->top), ids = at && data[at] >> 4 == 13 ? open_container(f, at, &refs) : 0;
  if (ids) *entries = refs / 2;
  return ids;
}
static size_t id_at(const struct file *f, size_t ids, size_t i) { return (size_t)number(f->data + ids + i * f->id_bytes, f->id_bytes); }

// 一个字节的整数，不是这样时返回 SETTINGS_OTHER
static int small(const struct file *f, size_t at) { return at && at + 1 < f->table && f->data[at] == 0x10 && f->data[at + 1] < 128 ? f->data[at + 1] : SETTINGS_OTHER; }

int settings_get(const uint8_t *data, size_t size, const char *key) {
  struct file f;
  size_t entries;
  const size_t ids = open_file((uint8_t *)(uintptr_t)data, size, &f, &entries), length = length_of(key);
  int value = ids ? SETTINGS_ABSENT : SETTINGS_UNKNOWN;
  for (size_t i = 0; ids && i < entries; i++) {
    if (!matches(&f, place(&f, id_at(&f, ids, i)), key, length)) continue;
    const int one = small(&f, place(&f, id_at(&f, ids, entries + i)));
    value = value == SETTINGS_ABSENT || value == one ? one : SETTINGS_OTHER;
  }
  return value;
}

enum settings_step settings_decide(int now, int record, uint8_t wanted) {
  enum { Missing = 2 };                        // ENOENT
  if (record && record != Missing) return SETTINGS_WAIT;
  return now == wanted ? SETTINGS_KEEP : !record && now != SETTINGS_ABSENT ? SETTINGS_CHOSEN : SETTINGS_CHANGE;
}

size_t settings_put(uint8_t *data, size_t size, size_t room, const char *key, uint8_t value) {
  const size_t length = length_of(key);
  struct file f;
  size_t entries, refs;
  if (size > room || value > 127 || !length || length > 255) return 0;
  const size_t ids = open_file(data, size, &f, &entries);
  if (!ids) return 0;
#define ENTRY(i) id_at(&f, ids, i)
  size_t found = 0, right = 0;                         // 同名的键有几个，其中几个已经是要的值
  for (size_t i = 0; i < entries; i++) {
    if (!matches(&f, place(&f, ENTRY(i)), key, length)) continue;
    found++;
    right += small(&f, place(&f, ENTRY(entries + i))) == value;
  }
  if (found && found == right) return size;

  // 新的内容：值、（没有这个键时）键、字典。字典沿用原来的编号，另外两个的编号接在最后
  const size_t added = found ? 1 : 2, objects = f.count + added, total = entries + !found;
  const size_t new_bytes = (objects - 1) >> 8 * f.id_bytes ? f.id_bytes + 1 : f.id_bytes;
  const size_t value_at = f.table, key_at = value_at + 2, dictionary_at = key_at + (found ? 0 : 3 + length);
  size_t table_at = dictionary_at + 4 + 2 * total * new_bytes;
  if (new_bytes > 2 || (objects - 1) >> 8 * new_bytes || total > 0xffff) return 0;       // 写出来的文件自己也要能再读
  for (size_t i = 0; new_bytes != f.id_bytes && i < f.count; i++) {
    const size_t at = place(&f, i), kind = at ? data[at] >> 4 : 0;
    if (i == f.top || (at && (kind < 10 || kind > 13))) continue;
    if (!open_container(&f, at, &refs) || refs > 0xffff) return 0;       // 有一个看不懂就不能换编号的宽度
    table_at += 4 + refs * new_bytes;
  }
  const size_t new_size = table_at + objects * 4 + TRAILER;
  if (new_size > room) return 0;
  // 新内容会盖住旧表和旧的结尾，所以先把旧表搬到新的位置，每个位置改用 4 个字节。新表总在旧表后面，从最后一个开始搬不会互相覆盖
  for (size_t i = f.count; i--;) {
    const uint64_t at = number(data + f.table + i * f.offset_bytes, f.offset_bytes);
    put(data + table_at + i * 4, 4, i == f.top ? dictionary_at : at);
  }
  put(data + table_at + f.count * 4, 4, value_at);
  data[value_at] = 0x10;
  data[value_at + 1] = value;
  if (!found) {
    put(data + table_at + (f.count + 1) * 4, 4, key_at);
    data[key_at] = 0x5f;
    data[key_at + 1] = 0x10;
    data[key_at + 2] = (uint8_t)length;
    for (size_t i = 0; i < length; i++) data[key_at + 3 + i] = (uint8_t)key[i];
  }
  // 旧的内容都在旧表之前，没有动过，可以照着抄
  uint8_t *out = data + dictionary_at;
  out += header(out, 13, total);
  for (size_t i = 0; i < 2 * total; i++, out += new_bytes) {
    const size_t entry = i % total;
    const bool is_value = i >= total;
    size_t id = entry == entries ? f.count + !is_value : ENTRY(is_value ? entries + entry : entry);
    if (is_value && entry < entries && found) {
      const size_t name = ENTRY(entry), name_at = name < f.count ? (size_t)number(data + table_at + name * 4, 4) : 0;
      if (name_at >= 8 && name_at < f.table && matches(&f, name_at, key, length)) id = f.count;
    }
    put(out, new_bytes, id);
  }
  for (size_t i = 0; new_bytes != f.id_bytes && i < f.count; i++) {
    const size_t at = (size_t)number(data + table_at + i * 4, 4), from = i == f.top ? 0 : open_container(&f, at, &refs);
    if (!from) continue;
    const uint8_t kind = data[at] >> 4;
    put(data + table_at + i * 4, 4, (uint64_t)(out - data));
    out += header(out, kind, kind == 13 ? refs / 2 : refs);
    for (size_t j = 0; j < refs; j++, out += new_bytes) put(out, new_bytes, number(data + from + j * f.id_bytes, f.id_bytes));
  }
#undef ENTRY
  uint8_t *end = data + table_at + objects * 4;
  for (size_t i = 0; i < 6; i++) end[i] = 0;
  end[6] = 4;
  end[7] = (uint8_t)new_bytes;
  put(end + 8, 8, objects);
  put(end + 16, 8, f.top);
  put(end + 24, 8, table_at);
  return new_size;
}
