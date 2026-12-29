// 系统调用跟踪，用来判断用户程序停在哪里。
//
// 启动参数 gts7l-trace=N：记录进程号不大于 N 的进程的 BSD 系统调用。没有或为 0 时不记录。
// 每次调用在进入和返回时各记一行；停住的调用只有进入的一行。
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/systm.h>

void gts7l_trace_syscall (int done, int code, const void *arguments, long long result);
}

static unsigned  mLastPid;

// 返回第几个参数是路径，没有时返回 -1
static int pathArgument (int code)
{
  switch (code) {
    case 5: case 398:             // open
    case 9: case 10: case 33: case 58: case 59: case 136: case 137: case 157:  // link unlink access readlink execve mkdir rmdir statfs
    case 188: case 190: case 338: case 340: case 345:  // stat lstat stat64 lstat64 statfs64
    case 220: case 234: case 244:  // getattrlist getxattr posix_spawn
      return 0;
    case 167:                      // mount(type, path, ...)
    case 463: case 464: case 466: case 470:  // openat faccessat fstatat64
      return 1;
    default:
      return -1;
  }
}

extern "C" void gts7l_trace_syscall (int done, int code, const void *arguments, long long result)
{
  int pid = proc_selfpid ();
  if ((mLastPid == 0) || (pid <= 0) || ((unsigned)pid > mLastPid)) {
    return;
  }

  auto  *a = static_cast<const uint64_t *> (arguments);
  if (done) {
    IOLog ("T%d %d = %lld\n", pid, code, result);
    return;
  }

  char    text[256] = {};
  size_t  length = 0;
  int     path = pathArgument (code);
  int     error = 0;
  if (path >= 0) {
    error = copyinstr (a[path], text, sizeof (text), &length);
  } else if ((code == 4) || (code == 397)) {
    // write 的内容往往就是错误信息
    error = copyin (a[1], text, a[2] < sizeof (text) - 1 ? a[2] : sizeof (text) - 1);
  } else if (code == 521) {
    error = copyinstr (a[4], text, sizeof (text), &length);  // abort_with_payload 的原因
  }

  text[sizeof (text) - 1] = 0;
  IOLog ("T%d %d(%llx, %llx, %llx, %llx) %s\n", pid, code, a[0], a[1], a[2], a[3], (error != 0) && (error != ENAMETOOLONG) ? "<unreadable>" : text);
}

extern "C" void gts7l_trace_start (void)
{
  PE_parse_boot_argn ("gts7l-trace", &mLastPid, sizeof (mLastPid));
}
