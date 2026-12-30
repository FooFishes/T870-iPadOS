// 在电脑上检查 KernelFile.cpp：哪一步出了错都不能当作写成了。run.sh 让它包含的内核头文件都指向 FakeVnode.h
#include "FakeVnode.h"
#include "../KernelFile.cpp"
#include <cstdio>
#include <initializer_list>

struct Fake fake;
static int checks, failures;
#define CHECK(x) (checks++, (x) || (failures++, printf("%d: %s\n", __LINE__, #x)))

static int write_file(struct Fake start, off_t at = 0)
{
  fake = start;
  const int  error = gts7l_file_write ("/x", "abcd", 4, at);
  CHECK(fake.opened == fake.closed);           // 打开了就一定要关闭
  return error;
}

int main ()
{
  CHECK(write_file ({}) == 0 && fake.written == 4 && fake.truncated == 1 && fake.full == 1 && !fake.normal);
  CHECK(write_file ({}, 128) == 0 && !fake.truncated);
  CHECK(write_file ({.open = 2}) == -2 && !fake.closed);
  // 文件系统不支持“连同缓存一起写”时才退一步
  for (int unsupported : {ENOTTY, ENOTSUP}) {
    CHECK(write_file ({.flush = unsupported}) == 0 && fake.normal == 1);
    CHECK(write_file ({.flush = unsupported, .sync = EIO}) == EIO);
  }
  CHECK(write_file ({.flush = EIO}) == EIO && !fake.normal);
  // 清空和写入也可能返回同样的错误码，那是没有写成，不能靠一次普通同步盖过去
  for (int error : {ENOTTY, ENOTSUP, EIO}) {
    CHECK(write_file ({.truncate = error}) == error && !fake.written && !fake.full && !fake.normal);
    CHECK(write_file ({.write = error}) == error && !fake.full && !fake.normal);
  }
  CHECK(write_file ({.left = 1}) == ENOSPC && !fake.full);
  CHECK(write_file ({.close = EIO}) == EIO);
  CHECK(write_file ({.flush = ENOSPC, .close = EIO}) == ENOSPC);
  printf ("%s: %d checks, %d failures\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
