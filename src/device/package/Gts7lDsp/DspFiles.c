/* SPDX-License-Identifier: MIT */
#include "DspFiles.h"
#include "DspWords.h"

enum { Missing = 2, BadFile = 9, NoMemory = 12, Exists = 17, NotFolder = 20, IsFolder = 21, Invalid = 22, TooMany = 24, TooLong = 27, Unsupported = 20 };
enum {
  Open = 0, Flush = 2, Close = 3, Read = 4, Write = 5, Tell = 8, Seek = 9, Length = 10, Rewind = 11, AtEnd = 12, HasError = 13, ClearError = 14,
  GetEnvironment = 16, OpenWithEnvironment = 19, Line = 20, Present = 22, Sync = 23, Remove = 24, OpenFolder = 26, CloseFolder = 27, ReadFolder = 28,
  MakeFolder = 29, RemoveFolder = 30, Status = 31, Truncate = 32, Rename = 33,
};

/* ---- 路径 ---- */

static int same(const char *a, const char *b) {
  while (*a && *a == *b) { a++; b++; }
  return *a == *b;
}
/* 整理路径：去掉多余的斜杠，处理 . 和 ..。固件用“登记目录/../文件名”这样的写法 */
static int clean(const char *from, char *to) {
  uint32_t n = 0;
  if (from[0] != '/') return 0;
  while (*from) {
    while (*from == '/') from++;
    uint32_t length = 0;
    while (from[length] && from[length] != '/') length++;
    if (!length || (length == 1 && from[0] == '.')) { from += length; continue; }
    if (length == 2 && from[0] == '.' && from[1] == '.') { while (n && to[--n] != '/') {} from += 2; continue; }
    if (n + 1 + length >= DSP_PATH) return 0;
    to[n++] = '/';
    while (length--) to[n++] = *from++;
  }
  if (!n) to[n++] = '/';
  to[n] = 0;
  return 1;
}
/* path 在 folder 里面时，返回剩下的部分 */
static const char *inside(const char *path, const char *folder) {
  while (*folder && *path == *folder) { path++; folder++; }
  return !*folder && *path == '/' && path[1] ? path + 1 : NULL;
}
static int find(const struct dsp_files *f, const char *path) {
  for (uint32_t i = 0; i < f->count; i++) if (f->files[i].used && same(f->files[i].path, path)) return (int)i;
  return -1;
}
/* 有文件在里面的路径也算目录 */
static int isFolder(const struct dsp_files *f, const char *path) {
  if (path[0] == '/' && !path[1]) return 1;
  for (uint32_t i = 0; i < f->count; i++)
    if (f->files[i].used && ((f->files[i].folder && same(f->files[i].path, path)) || inside(f->files[i].path, path))) return 1;
  return 0;
}
static int create(struct dsp_files *f, const char *path) {
  uint32_t i = 0;
  while (i < f->count && f->files[i].used) i++;
  if (i == DSP_FILES) return -1;
  if (i == f->count) f->count++;
  f->files[i] = (struct dsp_file){.used = 1};
  for (uint32_t n = 0; path[n]; n++) f->files[i].path[n] = path[n];
  return (int)i;
}
int dsp_files_add(struct dsp_files *f, const char *path, const uint8_t *data, uint32_t bytes) {
  char name[DSP_PATH];
  if (!clean(path, name) || find(f, name) >= 0) return 0;
  const int i = create(f, name);
  if (i < 0) return 0;
  f->files[i].fixed = data;
  f->files[i].size = bytes;
  f->files[i].folder = !data;
  return 1;
}
int dsp_files_load(struct dsp_files *f, const uint8_t *archive, size_t bytes) {
  int count = 0;
  for (size_t at = 0; at < bytes;) {
    if (bytes - at < 8) return -1;
    const uint32_t name = dsp_get32(archive + at), size = dsp_get32(archive + at + 4);
    char path[DSP_PATH];
    at += 8;
    if (!name || name >= DSP_PATH || name > bytes - at) return -1;
    for (uint32_t i = 0; i < name; i++) path[i] = (char)archive[at + i];
    path[name] = 0;
    at += (name + 3) & ~3u;
    if (at > bytes || size > bytes - at || !dsp_files_add(f, path, archive + at, size)) return -1;
    at += ((size_t)size + 3) & ~(size_t)3;
    count++;
  }
  return count;
}
void dsp_files_close(struct dsp_files *f) {
  for (uint32_t i = 0; i < DSP_OPEN; i++) f->open[i] = (struct dsp_open_file){0};
}
const struct dsp_file *dsp_files_find(const struct dsp_files *f, const char *path) {
  const int i = find(f, path);
  return i < 0 ? NULL : &f->files[i];
}

/* ---- 文件内容 ---- */

static const uint8_t *content(const struct dsp_file *file) { return file->fixed ? file->fixed : file->data; }
static int grow(struct dsp_files *f, struct dsp_file *file, uint32_t size) {
  if (size > DSP_FILE_MOST) return 0;
  if (size <= file->room) return 1;
  uint32_t room = file->room ? file->room : 256;
  while (room < size) room *= 2;
  uint8_t *data = (uint8_t *)f->resize(f->context, file->data, file->room, room);
  if (!data) return 0;
  file->data = data;
  file->room = room;
  return 1;
}
static void discard(struct dsp_files *f, struct dsp_file *file) {
  if (file->data) f->resize(f->context, file->data, file->room, 0);
  *file = (struct dsp_file){.used = 0};
}
static int busy(const struct dsp_files *f, uint32_t file) {
  for (uint32_t i = 0; i < DSP_OPEN; i++) if (f->open[i].used && !f->open[i].folder && f->open[i].file == file) return 1;
  return 0;
}

static int openFile(struct dsp_files *f, const char *path, const char *mode, uint32_t *handle) {
  char name[DSP_PATH];
  uint32_t slot = 0;
  int plus = 0;
  for (const char *m = mode; *m; m++) plus |= *m == '+';
  if (!clean(path, name)) return Missing;
  if (*mode != 'r' && *mode != 'w' && *mode != 'a') return Invalid;
  while (slot < DSP_OPEN && f->open[slot].used) slot++;
  if (slot == DSP_OPEN) return TooMany;
  int i = find(f, name);
  if ((i >= 0 && f->files[i].folder) || (i < 0 && isFolder(f, name))) return IsFolder;
  const int writes = *mode != 'r' || plus;
  if (i < 0 && *mode == 'r') return Missing;
  if (i < 0 && (i = create(f, name)) < 0) return NoMemory;
  if (writes && f->files[i].fixed) return 13;             /* 只读文件 */
  if (*mode == 'w') f->files[i].size = 0;
  f->open[slot] = (struct dsp_open_file){1, 0, *mode == 'r' || plus, (uint8_t)writes, *mode == 'a', (uint32_t)i, 0};
  *handle = slot + 1;
  return 0;
}
static struct dsp_open_file *opened(struct dsp_files *f, uint64_t handle, int folder) {
  if (!handle || handle > DSP_OPEN || !f->open[handle - 1].used || f->open[handle - 1].folder != folder) return NULL;
  return &f->open[handle - 1];
}
static int writeFile(struct dsp_files *f, struct dsp_open_file *o, const struct rpc_argument *data) {
  struct dsp_file *file = &f->files[o->file];
  if (!o->writable) return BadFile;
  if (o->append) o->at = file->size;
  if (o->at > DSP_FILE_MOST || data->bytes > DSP_FILE_MOST - o->at) return TooLong;
  if (!grow(f, file, o->at + data->bytes)) return NoMemory;
  for (uint32_t i = file->size; i < o->at; i++) file->data[i] = 0;
  for (uint32_t i = 0; i < data->bytes; i++) file->data[o->at + i] = data->data[i];
  o->at += data->bytes;
  if (o->at > file->size) file->size = o->at;
  f->written += data->bytes;
  return 0;
}

/* ---- 目录 ---- */

static int openFolder(struct dsp_files *f, const char *path, uint32_t *handle) {
  char name[DSP_PATH];
  uint32_t slot = 0;
  if (!clean(path, name) || !isFolder(f, name)) return clean(path, name) && find(f, name) >= 0 ? NotFolder : Missing;
  /* 只有里面有文件、自己没有登记过的目录，补上登记 */
  int i = find(f, name);
  if (i < 0) { if ((i = create(f, name)) < 0) return NoMemory; f->files[i].folder = 1; }
  while (slot < DSP_OPEN && f->open[slot].used) slot++;
  if (slot == DSP_OPEN) return TooMany;
  f->open[slot] = (struct dsp_open_file){1, 1, 0, 0, 0, (uint32_t)i, 0};
  *handle = slot + 1;
  return 0;
}
/* 下一项的名字。间接的子目录只在第一次遇到时列出 */
static int nextEntry(const struct dsp_files *f, struct dsp_open_file *o, uint8_t *name, uint32_t room, uint32_t *number) {
  const char *folder = f->files[o->file].path;
  while (o->at < f->count) {
    const uint32_t i = o->at++;
    const char *rest = f->files[i].used ? inside(f->files[i].path, folder) : NULL;
    if (!rest) continue;
    uint32_t length = 0;
    while (rest[length] && rest[length] != '/') length++;
    if (length >= room) continue;
    if (rest[length]) {
      int earlier = 0;
      for (uint32_t k = 0; k < f->count && !earlier; k++) {
        const char *other = f->files[k].used ? inside(f->files[k].path, folder) : NULL;
        uint32_t n = 0;
        while (other && n < length && other[n] == rest[n]) n++;
        if (other && n == length && (!other[n] || (other[n] == '/' && k < i))) earlier = 1;
      }
      if (earlier) continue;
    }
    for (uint32_t k = 0; k < length; k++) name[k] = (uint8_t)rest[k];
    name[length] = 0;
    *number = i + 1;
    return 1;
  }
  return 0;
}
static int removePath(struct dsp_files *f, const char *path, int folder) {
  char name[DSP_PATH];
  const int i = clean(path, name) ? find(f, name) : -1;
  if (i < 0) return Missing;
  if (f->files[i].fixed) return 13;
  if (f->files[i].folder != folder) return folder ? NotFolder : IsFolder;
  if (folder) { for (uint32_t k = 0; k < f->count; k++) if (f->files[k].used && inside(f->files[k].path, name)) return 39; }
  else if (busy(f, (uint32_t)i)) return 16;
  discard(f, &f->files[i]);
  return 0;
}
static int renamePath(struct dsp_files *f, const char *from, const char *to) {
  char a[DSP_PATH], b[DSP_PATH];
  const int i = clean(from, a) ? find(f, a) : -1;
  if (i < 0) return Missing;
  if (!clean(to, b) || f->files[i].fixed || f->files[i].folder) return Invalid;
  const int old = find(f, b);
  if (old == i) return 0;
  if (old >= 0) { const int result = removePath(f, b, 0); if (result) return result; }
  uint32_t n = 0;
  for (; b[n]; n++) f->files[i].path[n] = b[n];
  f->files[i].path[n] = 0;
  return 0;
}

/* ---- 调用 ---- */

/* 参数里的字符串，必须以零结尾 */
static const char *string(const struct rpc_argument *a) { return a->bytes && a->data && !a->data[a->bytes - 1] ? (const char *)a->data : NULL; }

int dsp_files_call(struct dsp_files *f, uint32_t scalars, const struct rpc_argument *arguments) {
  const uint32_t in = rpc_inputs(scalars), out = rpc_outputs(scalars);
  if (!in || in + out > RPC_ARGUMENTS || arguments[0].bytes < 4) return Unsupported;
  const uint8_t *numbers = arguments[0].data;
  const uint32_t words = arguments[0].bytes / 4, first = dsp_get32(numbers), second = words > 1 ? dsp_get32(numbers + 4) : 0;
  const uint32_t method = rpc_method(scalars) == Status ? first : rpc_method(scalars);
  uint8_t *result = out ? arguments[in].data : NULL;
  const uint32_t resultBytes = out ? arguments[in].bytes : 0;
  const struct rpc_argument *data = out > 1 ? &arguments[in + 1] : NULL;
  const char *path = in > 1 && method != Write ? string(&arguments[1]) : NULL;
  char name[DSP_PATH];
  uint32_t handle = 0;
  int status;
#define NEED(condition) if (!(condition)) return Invalid
  switch (method) {
    case Open:
    case OpenWithEnvironment: {
      const uint32_t nameAt = method == Open ? 1 : 3;
      NEED(in > nameAt + 1 && resultBytes >= 4);
      const char *file = string(&arguments[nameAt]), *mode = string(&arguments[nameAt + 1]);
      NEED(file && mode);
      status = openFile(f, file, mode, &handle);
      f->note(f->context, mode, file, status);
      dsp_put32(result, handle);
      return status;
    }
    case Close: {
      struct dsp_open_file *o = opened(f, first, 0);
      if (!o) return BadFile;
      o->used = 0;
      return 0;
    }
    case Flush: case Sync: case ClearError:
      return opened(f, first, 0) ? 0 : BadFile;
    case Read: case Line: {
      struct dsp_open_file *o = opened(f, first, 0);
      NEED(data && resultBytes >= (method == Read ? 8 : 4));
      if (!o || !o->readable) return BadFile;
      const struct dsp_file *file = &f->files[o->file];
      const uint32_t left = file->size > o->at ? file->size - o->at : 0;
      uint32_t n = method == Read ? data->bytes : data->bytes ? data->bytes - 1 : 0;
      if (n > left) n = left;
      for (uint32_t i = 0; i < n; i++) {
        data->data[i] = content(file)[o->at + i];
        if (method == Line && data->data[i] == '\n') n = i + 1;
      }
      o->at += n;
      if (method == Line) { if (data->bytes) data->data[n] = 0; dsp_put32(result, o->at == file->size); return 0; }
      dsp_put32(result, n);
      dsp_put32(result + 4, n < data->bytes);
      return 0;
    }
    case Write: {
      struct dsp_open_file *o = opened(f, first, 0);
      NEED(in > 1 && resultBytes >= 8);
      if (!o) return BadFile;
      status = writeFile(f, o, &arguments[1]);
      if (status) f->note(f->context, "write", f->files[o->file].path, status);
      dsp_put32(result, status ? 0 : arguments[1].bytes);
      dsp_put32(result + 4, 0);
      return status;
    }
    case Seek: {
      struct dsp_open_file *o = opened(f, first, 0);
      NEED(words >= 3);
      if (!o) return BadFile;
      const uint32_t from = dsp_get32(numbers + 8);
      const int64_t base = from == 0 ? 0 : from == 1 ? o->at : f->files[o->file].size, to = base + (int32_t)second;
      if (from > 2 || to < 0 || to > DSP_FILE_MOST) return Invalid;
      o->at = (uint32_t)to;
      return 0;
    }
    case Rewind: case Tell: case Length: case AtEnd: case HasError: {
      struct dsp_open_file *o = opened(f, first, 0);
      if (!o) return BadFile;
      if (method == Rewind) { o->at = 0; return 0; }
      NEED(resultBytes >= (method == Length ? 8 : 4));
      if (method == Length) dsp_put64(result, f->files[o->file].size);
      else dsp_put32(result, method == Tell ? o->at : method == AtEnd ? o->at >= f->files[o->file].size : 0);
      return 0;
    }
    case GetEnvironment:
      if (path) f->note(f->context, "getenv", path, Missing);
      return Missing;
    case Present:
      NEED(path && resultBytes >= 1);
      result[0] = clean(path, name) && (find(f, name) >= 0 || isFolder(f, name));
      return 0;
    case Remove: case RemoveFolder:
      NEED(path);
      return removePath(f, path, method == RemoveFolder);
    case OpenFolder:
      NEED(path && resultBytes >= 8);
      status = openFolder(f, path, &handle);
      f->note(f->context, "opendir", path, status);
      dsp_put64(result, handle);
      return status;
    case CloseFolder: case ReadFolder: {
      NEED(words >= 2);
      struct dsp_open_file *o = opened(f, dsp_get64(numbers), 1);
      if (!o) return BadFile;
      if (method == CloseFolder) { o->used = 0; return 0; }
      NEED(resultBytes >= 264);
      uint32_t number = 0;
      for (uint32_t i = 0; i < 264; i++) result[i] = 0;
      dsp_put32(result + 260, !nextEntry(f, o, result + 4, 255, &number));
      dsp_put32(result, number);
      return 0;
    }
    case MakeFolder:
      NEED(path);
      if (!clean(path, name)) return Invalid;
      if (find(f, name) >= 0 || isFolder(f, name)) return Exists;
      status = dsp_files_add(f, name, NULL, 0) ? 0 : NoMemory;
      f->note(f->context, "mkdir", name, status);
      return status;
    case Status: {
      NEED(path && resultBytes >= 96);
      const int valid = clean(path, name), i = valid ? find(f, name) : -1, folder = i < 0 ? valid && isFolder(f, name) : f->files[i].folder;
      if (i < 0 && !folder) { f->note(f->context, "stat", path, Missing); return Missing; }
      for (uint32_t k = 0; k < 96; k++) result[k] = 0;
      dsp_put64(result, 96);
      dsp_put64(result + 16, (uint64_t)(i < 0 ? DSP_FILES : i) + 1);
      dsp_put32(result + 24, folder ? 040755 : 0100644);
      dsp_put32(result + 28, 1);
      dsp_put64(result + 40, folder ? 0 : f->files[i].size);
      for (uint32_t k = 48; k < 96; k += 16) dsp_put64(result + k, 1230768000);   /* 固定的时间：2009 年 1 月 1 日 */
      return 0;
    }
    case Truncate: {
      struct dsp_open_file *o = opened(f, second, 0);
      NEED(words >= 3);
      const uint32_t size = dsp_get32(numbers + 8);
      if (!o || !o->writable) return BadFile;
      struct dsp_file *file = &f->files[o->file];
      if (!grow(f, file, size)) return NoMemory;
      for (uint32_t i = file->size; i < size; i++) file->data[i] = 0;
      file->size = size;
      return 0;
    }
    case Rename: {
      const char *to = in > 2 ? string(&arguments[2]) : NULL;
      NEED(path && to);
      status = renamePath(f, path, to);
      if (status) f->note(f->context, "rename", path, status);
      return status;
    }
    default:
      f->note(f->context, "unknown call", "", (int)method);
      return Unsupported;
  }
#undef NEED
}
