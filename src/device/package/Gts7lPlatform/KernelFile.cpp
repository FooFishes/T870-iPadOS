// SPDX-License-Identifier: MIT
// 在内核里写普通文件。重启记录和状态记录用它，调用者要能睡眠
#include "KernelFile.h"
#include <IOKit/IOLib.h>
extern "C" {
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/ubc.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
}

// 连同闪存自己的缓存一起写下去。只有文件系统不支持这个请求时才退一步；写盘出错就是没有写成，不能换个办法把它盖过去
static int flush (vnode_t file, vfs_context_t context)
{
  const int  error = VNOP_IOCTL (file, F_FULLFSYNC, nullptr, 0, context);
  return error == ENOTTY || error == ENOTSUP ? VNOP_FSYNC (file, MNT_WAIT, context) : error;
}

// 每次写完都关闭：vnode_open 得到的引用不放开，关机时卸载数据卷会一直等它（vnode_drain 没有期限）
extern "C" int gts7l_file_write (const char *path, const void *bytes, size_t length, off_t at)
{
  vfs_context_t  context = vfs_context_kernel ();
  vnode_t        file = nullptr;
  int            error = vnode_open (path, O_CREAT | FWRITE, 0644, VNODE_LOOKUP_NOFOLLOW, &file, context);
  if (error) { return -error; }
  if (at == 0) {  // vnode_open 不处理 O_TRUNC，不清空会留下上一次的内容
    struct vnode_attr  attributes;
    VATTR_INIT (&attributes);
    VATTR_SET (&attributes, va_data_size, 0);
    error = vnode_setattr (file, &attributes, context);
  }
  int  left = 0;
  if (!error) {
    error = vn_rdwr (UIO_WRITE, file, static_cast<caddr_t> (const_cast<void *> (bytes)), static_cast<int> (length), at, UIO_SYSSPACE,
                     IO_NODELOCKED | IO_SYNC, vfs_context_ucred (context), &left, vfs_context_proc (context));
  }
  if (!error && left) { error = ENOSPC; }
  if (!error) { error = flush (file, context); }   // 清空和写入的错误码不看种类，都是没有写成
  const int  closed = vnode_close (file, FWRITE, context);
  return error ? error : closed;
}
