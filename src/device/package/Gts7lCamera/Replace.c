#include "Replace.h"

int file_replace(const struct file_steps *steps, const struct wanted_file *f) {
  static const char suffix[] = ".new";
  enum { TooLong = 63, Damaged = 5 };                   // ENAMETOOLONG、EIO
  char fresh[FILE_PATH];
  size_t n = 0;
  if (!steps->same(steps->context, f->path, f)) return FILE_UNCHANGED;
  for (; f->path[n]; n++) {
    if (n + sizeof(suffix) >= sizeof(fresh)) return TooLong;
    fresh[n] = f->path[n];
  }
  for (size_t i = 0; i < sizeof(suffix); i++) fresh[n + i] = suffix[i];
  int error = steps->write(steps->context, fresh, f);
  if (!error) error = steps->same(steps->context, fresh, f);
  if (error == FILE_DIFFERENT) error = Damaged;
  if (!error) error = steps->rename(steps->context, fresh, f->path);
  if (!error) return FILE_REPLACED;
  steps->remove(steps->context, fresh);                 // 删不掉也没有关系，下次会先清空它
  return error;
}

int file_check(const struct file_steps *steps, const struct wanted_file *f, unsigned tries, void (*pause)(void)) {
  int result = steps->same(steps->context, f->path, f);
  while (result > 0 && --tries) {
    pause();
    result = steps->same(steps->context, f->path, f);
  }
  return result;
}
