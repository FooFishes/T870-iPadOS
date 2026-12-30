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

// 一个字节的整数，不是这样时返回 -1
static int small(const struct file *f, size_t at) { return at && at + 1 < f->table && f->data[at] == 0x10 && f->data[at + 1] < 128 ? f->data[at + 1] : -1; }

static bool same_value(const struct settings_value *a, const struct settings_value *b) {
  bool same = a->kind == b->kind && a->size == b->size;
  for (size_t i = 0; same && i < a->size; i++) same = a->raw[i] == b->raw[i];
  return same;
}
static bool starts(const char *text, size_t size, const char *with) {
  size_t i = 0;
  while (with[i]) { if (i == size || text[i] != with[i]) return false; i++; }
  return true;
}

// 占几个字节：空、是、否（0、8、9），整数（1），小数（2），日期（3）。其他种类都可能很长，返回 0
static size_t scalar(const struct file *f, size_t at) {
  if (!at) return 0;
  const uint8_t kind = f->data[at] >> 4, more = f->data[at] & 15;
  const size_t size = !kind ? 1 : kind <= 3 && more <= 4 ? 1 + ((size_t)1 << more) : 0;
  return size && size <= f->table - at ? size : 0;
}

bool settings_get(const uint8_t *data, size_t size, const char *key, struct settings_value *value) {
  struct file f;
  size_t entries;
  const size_t ids = open_file((uint8_t *)(uintptr_t)data, size, &f, &entries), length = length_of(key);
  *value = (struct settings_value){.kind = ids ? VALUE_ABSENT : VALUE_OTHER};
  for (size_t i = 0; ids && i < entries; i++) {
    if (!matches(&f, place(&f, id_at(&f, ids, i)), key, length)) continue;
    const size_t at = place(&f, id_at(&f, ids, entries + i));
    struct settings_value one = {.kind = VALUE_OTHER, .size = (uint8_t)scalar(&f, at)};
    if (one.size) one.kind = VALUE_RAW;
    for (size_t k = 0; k < one.size; k++) one.raw[k] = f.data[at + k];
    if (value->kind == VALUE_ABSENT) *value = one;
    else if (!same_value(value, &one)) *value = (struct settings_value){.kind = VALUE_OTHER};
  }
  return ids;
}

bool settings_is(const struct settings_value *value, uint8_t wanted) {
  if (value->kind != VALUE_RAW) return false;
  if (value->size == 1) return (value->raw[0] == 8 && !wanted) || (value->raw[0] == 9 && wanted == 1);
  if (value->raw[0] >> 4 != 1) return false;
  for (size_t i = 1; i + 1 < value->size; i++) if (value->raw[i]) return false;
  return value->raw[value->size - 1] == wanted;
}

// ---- 记录 ----
static size_t append(char *text, size_t at, const char *more) { while (*more) text[at++] = *more++; return at; }
size_t settings_text(const struct settings_value *value, char text[40]) {
  size_t at = 0;
  if (value->kind == VALUE_RAW && value->raw[0] == 0x10) {
    const uint8_t n = value->raw[1];
    if (n > 99) text[at++] = (char)('0' + n / 100);
    if (n > 9) text[at++] = (char)('0' + n / 10 % 10);
    text[at++] = (char)('0' + n % 10);
  } else if (value->kind == VALUE_RAW) {
    at = append(text, at, "raw ");
    for (size_t i = 0; i < value->size; i++) for (int shift = 4; shift >= 0; shift -= 4) text[at++] = "0123456789abcdef"[value->raw[i] >> shift & 15];
  } else at = append(text, at, value->kind == VALUE_ABSENT ? "not set" : "other");
  text[at] = 0;
  return at;
}
static struct settings_value value_of(const char *text, size_t size) {
  struct settings_value v = {.kind = VALUE_OTHER};
  if (starts(text, size, "not set") && size == 7) v.kind = VALUE_ABSENT;
  else if (starts(text, size, "raw ")) {
    const size_t digits = size - 4;
    if (!digits || digits % 2 || digits > 2 * sizeof(v.raw)) return v;
    for (size_t i = 0; i < digits; i++) {
      const char c = text[4 + i];
      const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
      if (digit < 0) return (struct settings_value){.kind = VALUE_OTHER};
      v.raw[i / 2] = (uint8_t)(v.raw[i / 2] << 4 | digit);
    }
    v.kind = VALUE_RAW;
    v.size = (uint8_t)(digits / 2);
  } else if (size && size <= 3) {
    unsigned n = 0;
    for (size_t i = 0; i < size; i++) { if (text[i] < '0' || text[i] > '9') return v; n = 10 * n + (unsigned)(text[i] - '0'); }
    if (n < 256) v = (struct settings_value){VALUE_RAW, 2, {0x10, (uint8_t)n}};
  }
  return v;
}

static const char stateLine[] = "state: ", *const beforeLine[SETTINGS_KEYS] = {"format before: ", "upgrade before: "};
size_t settings_record_write(const struct settings_record *r, char text[SETTINGS_RECORD]) {
  size_t at = append(text, append(text, 0, stateLine), r->finished ? "finished\n" : "started\n");
  for (int i = 0; i < SETTINGS_KEYS; i++) {
    at = append(text, at, beforeLine[i]);
    at += settings_text(&r->before[i], text + at);
    text[at++] = '\n';
  }
  text[at] = 0;
  return at;
}
void settings_record_read(const char *text, size_t size, struct settings_record *r) {
  *r = (struct settings_record){.finished = true, .before = {{.kind = VALUE_OTHER}, {.kind = VALUE_OTHER}}};
  for (size_t at = 0; at < size;) {
    size_t end = at;
    while (end < size && text[end] != '\n') end++;
    const char *line = text + at;
    const size_t length = end - at;
    if (length == 14 && starts(line, length, "state: started")) r->finished = false;
    for (int i = 0; i < SETTINGS_KEYS; i++) {
      const size_t name = length_of(beforeLine[i]);
      if (starts(line, length, beforeLine[i])) r->before[i] = value_of(line + name, length - name);
    }
    at = end + 1;
  }
}

static int save(const struct settings_steps *steps, const struct settings_record *r) {
  char text[SETTINGS_RECORD];
  const size_t size = settings_record_write(r, text);
  return steps->save_record(steps->context, text, size);
}
enum settings_step settings_apply(const struct settings_steps *steps, struct settings_job *job) {
  enum { Missing = 2, TooBig = 27, Unknown = 79 };     // ENOENT、EFBIG、EFTYPE
  struct settings_value *now = job->now;
  bool known = true, wanted[SETTINGS_KEYS], all = true;
  for (int i = 0; i < SETTINGS_KEYS; i++) {
    known &= settings_get(job->data, job->size, job->keys[i], &now[i]);
    all &= wanted[i] = settings_is(&now[i], job->wanted);
  }
  job->on = wanted[0];
  job->error = job->unfinished = 0;
  if (job->record_error && job->record_error != Missing) return SETTINGS_WAIT;
  if (!known) { job->error = Unknown; return SETTINGS_FAILED; }
  const bool first = job->record_error;
  struct settings_record r = {.finished = true};
  if (first) for (int i = 0; i < SETTINGS_KEYS; i++) r.before[i] = now[i];
  else settings_record_read(job->record, job->record_size, &r);

  if (!first && !wanted[0] && now[0].kind != VALUE_ABSENT) {
    const bool untouched = !r.finished && same_value(&now[0], &r.before[0]) && !(wanted[1] && r.before[1].kind != VALUE_OTHER && !settings_is(&r.before[1], job->wanted));
    if (!untouched) {                                  // 用户选的。记录还停在半路时补完，以后就不用再分辨
      if (!r.finished) { r.finished = true; job->unfinished = save(steps, &r); }
      return SETTINGS_CHOSEN;
    }
  }
  if (!all) {
    // 还没有记下的，现在的就是原来的。记不下来时不能改
    for (int i = 0; i < SETTINGS_KEYS; i++) {
      if (wanted[i]) continue;
      if (now[i].kind == VALUE_OTHER) return SETTINGS_LEFT;
      if (r.before[i].kind == VALUE_OTHER) r.before[i] = now[i];
    }
    size_t changed = job->size;
    for (int i = 0; i < SETTINGS_KEYS && changed; i++) if (!wanted[i]) changed = settings_put(job->data, changed, job->room, job->keys[i], job->wanted);
    // 写之前再读一遍：每一项都要能找到，而且已经是要的值
    for (int i = 0; i < SETTINGS_KEYS && changed; i++) {
      struct settings_value v;
      if (!settings_get(job->data, changed, job->keys[i], &v) || !settings_is(&v, job->wanted)) changed = 0;
    }
    job->error = !changed ? Unknown : changed > job->most ? TooBig : 0;
    r.finished = false;
    if (!job->error) job->error = save(steps, &r);
    if (!job->error) job->error = steps->save_settings(steps->context, job->data, changed);
    if (job->error) return SETTINGS_FAILED;            // 已经写了 started 也没有关系：值还是原来的，下次接着改
    job->on = true;
  }
  if (all && !first && r.finished) return SETTINGS_KEEP;
  r.finished = true;
  job->unfinished = save(steps, &r);
  return all ? SETTINGS_KEEP : SETTINGS_CHANGED;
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
