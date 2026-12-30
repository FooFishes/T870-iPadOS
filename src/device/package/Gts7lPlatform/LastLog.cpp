// SPDX-License-Identifier: MIT
// 重启前的最后记录。真机没有串口，冷重启又会清掉内存里的控制台日志，所以由内核在重启前的一刻
// 把控制台的末尾写进闪存。
//
// 位置是 ipados-hashes 分区末尾的 64 块（Gts7lUfs 的 prepareRecord）。它们不属于任何文件系统，写错了也碰不到别的文件。
// 写入用自己的一份内存和请求槽，panic 时别的核心停在半路上的读写不受影响；控制器已经停下时放弃，不强行接管。
// 用 src/remote/record.py 从 TWRP 取回，有两种情况：
//   开头是 “restart type …”    内核自己重启的，后面是 panic 信息和控制台日志
//   开头是 “no record”         没有经过内核就停了，也就是硬件复位或断电
// 每次开机把上一次的记录存成普通文件 /private/var/gts7l-last.txt，确实写进磁盘以后才清掉。在那之前又重启时，两条都留着（LastRecord.h）。
// 最后记录只装得下最近几分钟，启动阶段的日志会被后来的挤掉，所以开机一分钟时把那时的控制台另存一份 /private/var/gts7l-start.txt。
//
// 启动参数
//   gts7l-last=1        启用
//   gts7l-last=2        启用，准备好 10 秒后故意 panic，用来检验
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include "KernelFile.h"
#include "LastRecord.h"
extern "C" {
#include <kern/thread.h>
#include <sys/proc.h>
vm_offset_t ml_io_map_wcomb (vm_offset_t physical, vm_size_t size);
extern char  *debug_buf_base, *debug_buf_ptr;  // osfmk/kern/debug.h，panic 信息
size_t gts7l_ufs_record_size (void);
bool   gts7l_ufs_record_read (void *bytes);
bool   gts7l_ufs_record_write (void (*fill)(uint8_t *bytes, size_t length), bool last, bool panicked);
}

#define LOG(format, ...) IOLog ("Gts7lPlatform: " format "\n", ##__VA_ARGS__)

namespace {
struct Console {  // 与 patches/xnu/ramoops-console.patch 相同
  uint32_t  signature, start, size;
  uint8_t   data[];
};

const volatile Console  *console;
uint32_t                capacity;
struct last_gate        turn;
bool                    unsaved;          // 前一半还放着上一次的记录，没有存成文件。两个线程都会用，只用原子操作
unsigned                restartType;
const char              *endedBy, *storageProblem, *volumeState;
uintptr_t               callers[10];

unsigned seconds ()
{
  uint64_t  nanoseconds;
  absolutetime_to_nanoseconds (mach_absolute_time (), &nanoseconds);
  return static_cast<unsigned> (nanoseconds / NSEC_PER_SEC);
}

void empty (uint8_t *bytes, size_t length)
{
  memset (bytes, '\n', length);
  const int  used = scnprintf (reinterpret_cast<char *> (bytes), length, "no record, boot %llx", mach_absolute_time ());
  bytes[used] = '\n';
}

// 控制台最后的内容，最多 room 字节。返回复制了多少
size_t copyConsole (uint8_t *bytes, size_t room)
{
  if (!console || console->start >= capacity || console->size > capacity) { return 0; }
  uint32_t  want = console->size, start = console->start;
  if (want > room) { want = static_cast<uint32_t> (room); }
  for (uint32_t i = 0, at = (start + capacity - want) % capacity; i < want; i++, at = at + 1 == capacity ? 0 : at + 1) { bytes[i] = console->data[at]; }
  return want;
}

// 存成普通文件。数据分区由 launchd 启动前的补丁挂载，之前打不开这个文件
int write (const char *path, const uint8_t *bytes, size_t length)
{
  int  error = 0;
  for (unsigned attempt = 0, failures = 0; attempt < 240 && failures < 5; attempt++, IOSleep (500)) {
    error = gts7l_file_write (path, bytes, length, 0);
    if (!error) { break; }
    failures += error > 0;
  }
  return error;
}

bool save (const uint8_t *bytes, size_t length)
{
  length = last_length (bytes, length);
  const int  error = write ("/private/var/gts7l-last.txt", bytes, length);
  LOG ("last record of the previous start %s, %lu bytes (%d)", error ? "NOT saved, it stays in the flash" : "saved", length, error);
  return !error;
}

void saveStart (uint8_t *bytes, size_t size)
{
  if (const unsigned now = seconds (); now < 60) { IOSleep ((60 - now) * 1000); }
  const size_t  length = copyConsole (bytes, size);
  if (length == 0) { return; }
  const int  error = write ("/private/var/gts7l-start.txt", bytes, length);
  LOG ("log of the start %s, %lu bytes (%d)", error ? "NOT saved" : "saved", length, error);
}

const uint8_t  *source;
void copySource (uint8_t *bytes, size_t length) { memcpy (bytes, source, length); }
bool put (const uint8_t *bytes) { source = bytes; return gts7l_ufs_record_write (copySource, false, false); }

void prepare (void *mode, wait_result_t)
{
  const size_t  size = gts7l_ufs_record_size ();
  auto          *const bytes = size ? static_cast<uint8_t *> (IOMallocData (3 * size)) : nullptr;
  if (!bytes) { LOG ("last record unavailable, %s", size ? "no memory" : "no place in the flash"); return; }
  uint8_t       *const area = bytes + size, *const check = area + size;
  bool          good = false, previous = false;
  if (gts7l_ufs_record_read (bytes)) {
    previous = last_newest (bytes, size) < size;
    memcpy (area, bytes, size);
    // 用将来写记录的同一条路写一次，再从平时的路读回来核对。上一次的记录存成文件之前不能清掉，缩到前一半；
    // 空着的部分写上这次开机的时刻，读回来相同才能证明是刚刚写下去的
    last_keep (area, size);
    if (previous) { empty (area + size / 2, size / 2); } else { empty (area, size); }
    good = put (area) && gts7l_ufs_record_read (check) && memcmp (check, area, size) == 0;
  }
  __atomic_store_n (&unsaved, previous, __ATOMIC_SEQ_CST);
  if (good) { last_ready (&turn); }
  LOG ("last record %s, previous start %s", good ? "ready" : "unavailable", previous ? "left one" : "left none");
  // 存文件时随时可能重启。从这里到清空之间已经写了新的，就不能再清
  const bool    saved = previous && save (bytes, size);
  if (saved) {
    // 上一次没有收尾完时，这里是恢复的结果：文件系统退回它最后一个完整的状态，数据卷又挂上了，刚刚那次写入也得到了闪存的确认
    char  text[200];
    if (!last_ended (bytes, size, text, sizeof (text))) { LOG ("the previous start did not end completely (%s); the data volume is mounted and takes writes again", text); }
  }
  if (saved && last_clear_begin (&turn)) {
    empty (area, size);
    if (put (area)) { __atomic_store_n (&unsaved, false, __ATOMIC_SEQ_CST); }
    last_clear_end (&turn);
  }
  if (mode && good) {
    IOSleep (10000);
    panic ("gts7l-last=2: test");
  }
  saveStart (bytes, size);
  IOFreeData (bytes, 3 * size);
}

// 前一半若还有上一次的记录，原样留着：这块内存只有这里和 copySource 会改
void fill (uint8_t *bytes, size_t length)
{
  // 只读一次：强行接手时，清空的一方可能刚好做完。读到旧的值也没有关系，那时前一半是空记录，这一条写在后一半
  const bool  later = __atomic_load_n (&unsaved, __ATOMIC_SEQ_CST);
  if (later) { bytes += length / 2; length /= 2; }
  char    *text = reinterpret_cast<char *> (bytes);
  char    name[33] = {};
  size_t  used = 0;
  proc_selfname (name, sizeof (name));
  used += scnprintf (text, length, "%s%u after %u s, process %s, called from", later ? LAST_LATER : LAST_FIRST, restartType, seconds (), name);
  for (uintptr_t caller : callers) { used += scnprintf (text + used, length - used, " %lx", caller); }
  used += scnprintf (text + used, length - used, "\nended by: %s" LAST_STORAGE "%s" LAST_VOLUMES "%s\n---- panic\n", endedBy, storageProblem ? storageProblem : LAST_WRITTEN, volumeState);

  size_t  panicked = debug_buf_base && debug_buf_ptr > debug_buf_base ? static_cast<size_t> (debug_buf_ptr - debug_buf_base) : 0;
  if (panicked > length / 4) { panicked = length / 4; }
  memcpy (text + used, debug_buf_base, panicked);
  used += panicked;
  used += scnprintf (text + used, length - used, LAST_CONSOLE);

  used += copyConsole (bytes + used, length - used);
  memset (bytes + used, '\n', length - used);
}
}

// 切断电源之前调用，之后不再返回到系统。cause 是谁、因为什么要断电，problem 是闪存没有写完的原因，volumes 是各个卷的情况，panicked 时没有收尾，也不能睡眠
extern "C" void gts7l_last_write (unsigned type, const char *cause, const char *problem, const char *volumes, bool panicked)
{
  // 清空只有一次写入，等它做完。等 200 毫秒还没有做完，多半是那个核心已经停住了
  enum last_state  mine;
  for (int waited = 0; (mine = last_take (&turn, waited >= 200)) == LAST_CLEARING; waited++) {
    if (panicked) { IODelay (1000); } else { IOSleep (1); }
  }
  if (mine != LAST_TAKEN) { return; }
  restartType = type;
  endedBy = cause;
  storageProblem = panicked ? "not closed, the kernel stopped by itself" : problem;
  volumeState = volumes;
  auto  *frame = static_cast<uintptr_t *> (__builtin_frame_address (0));
  for (uintptr_t &caller : callers) {
    if (!frame || (reinterpret_cast<uintptr_t> (frame) & 15)) { break; }
    caller = ml_static_unslide (frame[1]);
    auto  *next = reinterpret_cast<uintptr_t *> (frame[0]);
    if (next <= frame) { break; }
    frame = next;
  }
  // 第一次调用就作废了 prepare 和清空的写入许可。它们已经发出的那一条要等做完，几毫秒的事；等不到就没有这条记录
  for (int attempt = 0; !gts7l_ufs_record_write (fill, true, panicked) && attempt < 200; attempt++) {
    if (panicked) { IODelay (1000); } else { IOSleep (5); }
  }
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
