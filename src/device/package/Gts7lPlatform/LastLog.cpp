// SPDX-License-Identifier: MIT
// 重启前的最后记录。真机没有串口，冷重启又会清掉内存里的控制台日志，所以由内核在重启前的一刻
// 把控制台的末尾写进闪存。
//
// 位置是 ipados-hashes 分区末尾的 64 块（Gts7lUfs 的 prepareRecord）。它们不属于任何文件系统，写错了也碰不到别的文件。
// 写入用自己的一份内存和请求槽，panic 时别的核心停在半路上的读写不受影响；控制器已经停下时放弃，不强行接管。
// 用 src/remote/record.py 从 TWRP 取回，有两种情况：
//   开头是 “restart type …”    内核自己重启的，后面是 panic 信息和控制台日志
//   开头是 “no record”         没有经过内核就停了，也就是硬件复位或断电
// 每次开机先把上一次的记录存成普通文件 /private/var/gts7l-last.txt，再清掉。
//
// 启动参数
//   gts7l-last=1        启用
//   gts7l-last=2        启用，准备好 10 秒后故意 panic，用来检验
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <kern/thread.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/vnode.h>
vm_offset_t ml_io_map_wcomb (vm_offset_t physical, vm_size_t size);
extern char  *debug_buf_base, *debug_buf_ptr;  // osfmk/kern/debug.h，panic 信息
size_t gts7l_ufs_record_size (void);
bool   gts7l_ufs_record_read (void *bytes);
bool   gts7l_ufs_record_write (void (*fill)(uint8_t *bytes, size_t length), bool panicked);
}

namespace {
struct Console {  // 与 patches/xnu/ramoops-console.patch 相同
  uint32_t  signature, start, size;
  uint8_t   data[];
};

constexpr char          written[] = "restart type ";
const volatile Console  *console;
uint32_t                capacity;
uint32_t                armed;
uint64_t                boot;
unsigned                restartType;
const char              *storageProblem;
uintptr_t               callers[10];

unsigned seconds ()
{
  uint64_t  nanoseconds;
  absolutetime_to_nanoseconds (mach_absolute_time (), &nanoseconds);
  return static_cast<unsigned> (nanoseconds / NSEC_PER_SEC);
}

void fillEmpty (uint8_t *bytes, size_t length)
{
  memset (bytes, '\n', length);
  const int  used = scnprintf (reinterpret_cast<char *> (bytes), length, "no record, boot %llx", boot);
  bytes[used] = '\n';
}

// 上一次的记录存成普通文件。数据分区由 launchd 启动前的补丁挂载，之前打不开这个文件
void save (uint8_t *bytes, size_t length)
{
  vfs_context_t  context = vfs_context_kernel ();
  vnode_t        file = nullptr;
  while (length > 1 && bytes[length - 1] == '\n' && bytes[length - 2] == '\n') { length--; }
  for (unsigned attempt = 0; vnode_open ("/private/var/gts7l-last.txt", O_CREAT | O_TRUNC | FWRITE, 0644, VNODE_LOOKUP_NOFOLLOW, &file, context); attempt++) {
    if (attempt == 240) { return; }
    IOSleep (500);
  }
  int        left = 0;
  const int  error = vn_rdwr (UIO_WRITE, file, reinterpret_cast<caddr_t> (bytes), static_cast<int> (length), 0, UIO_SYSSPACE, IO_NODELOCKED,
                              vfs_context_ucred (context), &left, vfs_context_proc (context));
  vnode_close (file, FWRITE, context);
  IOLog ("Gts7lPlatform: last record of the previous start saved, %lu bytes (%d)\n", length, error);
}

void prepare (void *mode, wait_result_t)
{
  const size_t  size = gts7l_ufs_record_size ();
  auto          *bytes = size ? static_cast<uint8_t *> (IOMallocData (size)) : nullptr;
  auto          *check = size ? static_cast<uint8_t *> (IOMallocData (size)) : nullptr;
  bool          good = false, previous = false;
  if (bytes && check && gts7l_ufs_record_read (bytes)) {
    previous = memcmp (bytes, written, sizeof (written) - 1) == 0;
    // 用将来写记录的同一条路写一次，再从平时的路读回来核对
    boot = mach_absolute_time ();
    good = gts7l_ufs_record_write (fillEmpty, false) && gts7l_ufs_record_read (check);
    if (good && previous) {
      // bytes 里是上一次的记录，不能覆盖，所以只比较开头的一行
      char  line[48] = {};
      scnprintf (line, sizeof (line), "no record, boot %llx\n", boot);
      good = memcmp (check, line, strlen (line)) == 0;
    } else if (good) {
      fillEmpty (bytes, size);
      good = memcmp (check, bytes, size) == 0;
    }
  }
  __atomic_store_n (&armed, good, __ATOMIC_SEQ_CST);
  IOLog ("Gts7lPlatform: last record %s, previous start %s\n", good ? "ready" : "unavailable", previous ? "left one" : "left none");
  if (previous) { save (bytes, size); }
  if (bytes) { IOFreeData (bytes, size); }
  if (check) { IOFreeData (check, size); }
  if (mode && good) {
    IOSleep (10000);
    panic ("gts7l-last=2: test");
  }
}

void fill (uint8_t *bytes, size_t length)
{
  char    *text = reinterpret_cast<char *> (bytes);
  char    name[33] = {};
  size_t  used = 0;
  proc_selfname (name, sizeof (name));
  used += scnprintf (text, length, "%s%u after %u s, process %s, called from", written, restartType, seconds (), name);
  for (uintptr_t caller : callers) { used += scnprintf (text + used, length - used, " %lx", caller); }
  used += scnprintf (text + used, length - used, "\nstorage: %s\n---- panic\n", storageProblem ? storageProblem : "everything written");

  size_t  panicked = debug_buf_base && debug_buf_ptr > debug_buf_base ? static_cast<size_t> (debug_buf_ptr - debug_buf_base) : 0;
  if (panicked > length / 4) { panicked = length / 4; }
  memcpy (text + used, debug_buf_base, panicked);
  used += panicked;
  used += scnprintf (text + used, length - used, "\n---- console\n");

  if (console && console->start < capacity && console->size <= capacity) {
    uint32_t  want = console->size, start = console->start;
    if (want > length - used) { want = static_cast<uint32_t> (length - used); }
    for (uint32_t i = 0, at = (start + capacity - want) % capacity; i < want; i++, at = at + 1 == capacity ? 0 : at + 1) { bytes[used++] = console->data[at]; }
  }
  memset (bytes + used, '\n', length - used);
}
}

// 切断电源之前调用，之后不再返回到系统。problem 是闪存没有写完的原因，panicked 时没有收尾，也不能睡眠
extern "C" void gts7l_last_write (unsigned type, const char *problem, bool panicked)
{
  if (!__atomic_exchange_n (&armed, 0, __ATOMIC_SEQ_CST)) { return; }
  restartType = type;
  storageProblem = panicked ? "not closed, the kernel stopped by itself" : problem;
  auto  *frame = static_cast<uintptr_t *> (__builtin_frame_address (0));
  for (uintptr_t &caller : callers) {
    if (!frame || (reinterpret_cast<uintptr_t> (frame) & 15)) { break; }
    caller = ml_static_unslide (frame[1]);
    auto  *next = reinterpret_cast<uintptr_t *> (frame[0]);
    if (next <= frame) { break; }
    frame = next;
  }
  gts7l_ufs_record_write (fill, panicked);
}

extern "C" void gts7l_last_start (void)
{
  uint32_t  mode = 0, size = 0x40000;
  uint64_t  base = 0;
  if (!PE_parse_boot_argn ("gts7l-last", &mode, sizeof (mode)) || !mode) { return; }
  if (PE_parse_boot_argn ("ramoops", &base, sizeof (base)) && base) {
    PE_parse_boot_argn ("ramoops-size", &size, sizeof (size));
    console = reinterpret_cast<const volatile Console *> (ml_io_map_wcomb (base, size));
    capacity = size - static_cast<uint32_t> (sizeof (Console));
  }
  thread_t  thread;
  if (kernel_thread_start (prepare, reinterpret_cast<void *> (static_cast<uintptr_t> (mode == 2)), &thread) == KERN_SUCCESS) { thread_deallocate (thread); }
}
