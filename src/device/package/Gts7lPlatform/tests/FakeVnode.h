// KernelFile.cpp 用到的内核接口的替身。每一步返回指定的错误，并记下调用了几次
#pragma once
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <sys/types.h>

struct Fake {
  int  open, truncate, write, left, flush, sync, close;                  // 各步返回的错误，left 是没有写完的字节数
  int  opened, truncated, written, full, normal, closed;                 // 各步做了几次，written 是字节数
};
extern struct Fake fake;

struct vnode { int unused; };
typedef struct vnode *vnode_t;
typedef int *vfs_context_t, *kauth_cred_t, *proc_t;
struct vnode_attr { uint64_t va_data_size; };
enum { O_CREAT = 1, FWRITE = 2, VNODE_LOOKUP_NOFOLLOW = 1, UIO_WRITE, UIO_SYSSPACE, IO_NODELOCKED = 1, IO_SYNC = 2, F_FULLFSYNC = 51, MNT_WAIT = 1 };
#define VATTR_INIT(a) ((a)->va_data_size = 1)
#define VATTR_SET(a, name, value) ((a)->name = (value))

static struct vnode theFile;
inline vfs_context_t vfs_context_kernel () { return nullptr; }
inline kauth_cred_t vfs_context_ucred (vfs_context_t) { return nullptr; }
inline proc_t vfs_context_proc (vfs_context_t) { return nullptr; }
inline int vnode_open (const char *, int, int, int, vnode_t *file, vfs_context_t) { if (fake.open) { return fake.open; } fake.opened++; *file = &theFile; return 0; }
inline int vnode_setattr (vnode_t, struct vnode_attr *a, vfs_context_t) { if (a->va_data_size) { return EINVAL; } fake.truncated++; return fake.truncate; }
inline int vn_rdwr (int, vnode_t, caddr_t, int length, off_t, int, int, kauth_cred_t, int *left, proc_t)
{
  if (fake.write) { return fake.write; }
  *left = fake.left;
  fake.written += length - fake.left;
  return 0;
}
inline int VNOP_IOCTL (vnode_t, unsigned long, caddr_t, int, vfs_context_t) { fake.full++; return fake.flush; }
inline int VNOP_FSYNC (vnode_t, int, vfs_context_t) { fake.normal++; return fake.sync; }
inline int vnode_close (vnode_t, int, vfs_context_t) { fake.closed++; return fake.close; }
