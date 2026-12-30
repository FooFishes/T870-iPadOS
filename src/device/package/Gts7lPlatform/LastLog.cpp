// SPDX-License-Identifier: MIT
// 重启前的最后记录。真机没有串口，冷重启又会清掉内存里的控制台日志，所以由内核在重启前的一刻
// 把控制台的末尾直接写进闪存，存在 /private/var/gts7l-last.txt。取回后有三种情况：
//   开头是 “restart type …”    内核自己重启的，后面是 panic 信息和控制台日志
//   开头是 “no record”         没有经过内核就停了，也就是硬件复位或断电
//   文件不是这次启动写的       启动得太短，还没有准备好
//
// panic 时文件系统不能用，所以先建好文件、查出每一块在分区里的位置，从分区读回来核对无误才启用。
// 写入由 Gts7lUfs 完成，范围仍然只限 ipados-data 分区。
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
#include <sys/vnode_if.h>
vm_offset_t ml_io_map_wcomb (vm_offset_t physical, vm_size_t size);
extern char  *debug_buf_base, *debug_buf_ptr;  // osfmk/kern/debug.h，panic 信息
bool gts7l_ufs_read_data_block (uint64_t block, void *bytes);
bool gts7l_ufs_write_last (const uint64_t *blocks, unsigned count, void (*fill)(uint8_t *bytes, size_t length));
}

namespace {
constexpr unsigned  blockSize = 4096, blockCount = 64;

struct Console {  // 与 patches/xnu/ramoops-console.patch 相同
  uint32_t  signature, start, size;
  uint8_t   data[];
};

const volatile Console *console;
uint32_t                capacity;
uint64_t                blocks[blockCount];
volatile bool           armed;
unsigned                restartType;
uintptr_t               callers[10];

unsigned seconds ()
{
  uint64_t  nanoseconds;
  absolutetime_to_nanoseconds (mach_absolute_time (), &nanoseconds);
  return static_cast<unsigned> (nanoseconds / NSEC_PER_SEC);
}

// 每一块的内容都不同，这样能核对位置
void emptyBlock (char *block, unsigned index, uint64_t boot)
{
  memset (block, ' ', blockSize);
  const int  used = scnprintf (block, blockSize, "no record, block %u, boot %llx", index, boot);
  block[used] = ' ';
  block[blockSize - 1] = '\n';
}

bool arm (char *wrote, char *read)
{
  vfs_context_t   context = vfs_context_kernel ();
  const uint64_t  boot = mach_absolute_time ();
  vnode_t         file = nullptr;
  if (vnode_open ("/private/var/gts7l-last.txt", O_CREAT | FREAD | FWRITE, 0644, VNODE_LOOKUP_NOFOLLOW, &file, context)) { return false; }

  bool  good = true;
  for (unsigned i = 0; good && i < blockCount; i++) {
    int  left = 0;
    emptyBlock (wrote, i, boot);
    good = vn_rdwr (UIO_WRITE, file, wrote, blockSize, static_cast<off_t> (i) * blockSize, UIO_SYSSPACE, IO_NODELOCKED | IO_SYNC, vfs_context_ucred (context),
                    &left, vfs_context_proc (context)) == 0 && left == 0;
  }
  good = good && VNOP_IOCTL (file, F_FULLFSYNC, nullptr, 0, context) == 0;
  for (unsigned i = 0; good && i < blockCount; i++) {
    daddr64_t  block = -1;
    size_t     run = 0;
    const int  error = VNOP_BLOCKMAP (file, static_cast<off_t> (i) * blockSize, blockSize, &block, &run, nullptr, VNODE_READ, context);
    emptyBlock (wrote, i, boot);
    good = !error && block > 0 && run >= blockSize && gts7l_ufs_read_data_block (static_cast<uint64_t> (block), read) && memcmp (wrote, read, blockSize) == 0;
    if (!good) { IOLog ("Gts7lPlatform: last record: block %u is not at %lld (error %d, run %lu)\n", i, block, error, run); }
    blocks[i] = static_cast<uint64_t> (block);
  }
  vnode_close (file, FWRITE, context);
  armed = good;
  IOLog ("Gts7lPlatform: last record %s, first block %llu\n", good ? "ready" : "unavailable", blocks[0]);
  return true;
}

void prepare (void *mode, wait_result_t)
{
  char  *wrote = static_cast<char *> (IOMallocData (blockSize)), *read = static_cast<char *> (IOMallocData (blockSize));
  // 数据分区由 launchd 启动前的补丁挂载，之前打不开这个文件
  for (unsigned attempt = 0; wrote && read && attempt < 240 && !arm (wrote, read); attempt++) { IOSleep (500); }
  if (wrote) { IOFreeData (wrote, blockSize); }
  if (read) { IOFreeData (read, blockSize); }
  if (mode && armed) {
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
  used += scnprintf (text, length, "restart type %u after %u s, process %s, called from", restartType, seconds (), name);
  for (uintptr_t caller : callers) { used += scnprintf (text + used, length - used, " %lx", caller); }
  used += scnprintf (text + used, length - used, "\n---- panic\n");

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

// 由 haltRestart 调用，之后不再返回到系统
extern "C" void gts7l_last_write (unsigned type)
{
  if (!armed) { return; }
  armed = false;
  restartType = type;
  auto  *frame = static_cast<uintptr_t *> (__builtin_frame_address (0));
  for (uintptr_t &caller : callers) {
    if (!frame || (reinterpret_cast<uintptr_t> (frame) & 15)) { break; }
    caller = ml_static_unslide (frame[1]);
    auto  *next = reinterpret_cast<uintptr_t *> (frame[0]);
    if (next <= frame) { break; }
    frame = next;
  }
  gts7l_ufs_write_last (blocks, blockCount, fill);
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
