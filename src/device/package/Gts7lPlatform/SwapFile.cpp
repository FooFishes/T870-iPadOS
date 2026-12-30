// 交换文件。
//
// 内核在开机第一秒就想建交换文件，那时数据分区还没有挂载，失败后要等到第一次换出内存才会再试，那时内存已经很紧张。
// 这里等数据分区挂载后提醒内核，让它提前建好。文件由内核自己创建和管理，在 /private/var/vm。
//
// 启动参数
//   gts7l-swap=1            启用。要同时有 kern.swap_all_apps=1 和 vm_compressor=4，内核才会使用交换文件
//   gts7l-swap-test=<MiB>   只用于测试：占住这么多可以换出的内存，写满压缩不了的内容，反复读回核对 20 轮，然后释放。
//                           每一轮写出这期间换出、换入了多少页；一直是 0 就说明内存还够，什么也没有验证
//                           内存不够时系统会先结束后台程序，所以不要和别的测试一起做
//   gts7l-swap-test-at=<秒> 开机多久以后开始测试，默认 90
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <mach/host_info.h>
#include <mach/vm_statistics.h>
#include <sys/vnode.h>
extern int       vm_swapfile_create_needed;   // 只用它的地址，建文件的线程在上面等待
extern int       vm_num_swap_files;
extern vm_map_t  kernel_map;
kern_return_t    kmem_alloc_pageable_external (vm_map_t map, vm_offset_t *address, vm_size_t size);
void             kmem_free_external (vm_map_t map, vm_offset_t address, vm_size_t size);
void             gts7l_swap_start (void);
}

static bool HaveSwapFolder ()
{
  vnode_t        folder  = nullptr;
  vfs_context_t  context = vfs_context_kernel ();
  if (vnode_lookup ("/private/var/vm", 0, &folder, context) != 0) { return false; }
  const bool  writable = !vnode_vfsisrdonly (folder);
  vnode_put (folder);
  return writable;
}

// 第 page 页应有的内容。每页都不同，也没有规律，所以既压缩不了，也不会读到别的页却没有发现
static uint64_t next (uint64_t *state)
{
  *state ^= *state << 13; *state ^= *state >> 7; *state ^= *state << 17;
  return *state;
}
static uint64_t seed (uint64_t page) { return (page + 1) * 0x9e3779b97f4a7c15ull; }

static void TestSwap (void *, wait_result_t)
{
  constexpr unsigned  chunk = 256, most = 32;          // 每块 256 MiB，最多 8 GiB
  constexpr size_t    words = (chunk << 20) / sizeof (uint64_t), pageWords = PAGE_MAX_SIZE / sizeof (uint64_t);
  static uint64_t     *blocks[most];
  unsigned            wanted = 0, at = 90, count = 0;
  PE_parse_boot_argn ("gts7l-swap-test", &wanted, sizeof (wanted));
  PE_parse_boot_argn ("gts7l-swap-test-at", &at, sizeof (at));
  uint64_t  uptime;
  absolutetime_to_nanoseconds (mach_absolute_time (), &uptime);
  if (uptime / NSEC_PER_SEC < at) { IOSleep ((at - static_cast<unsigned> (uptime / NSEC_PER_SEC)) * 1000); }
  for (; (count < most) && (count * chunk < wanted); count++) {
    // 不用 IOMallocPageable：它和所有驱动共用 16 个 96 MiB 的区域，占满了别的驱动就申请不到
    vm_offset_t  address = 0;
    if (kmem_alloc_pageable_external (kernel_map, &address, chunk << 20) != KERN_SUCCESS) { break; }
    uint64_t  *block = blocks[count] = reinterpret_cast<uint64_t *> (address);
    for (size_t i = 0; i < words; i += pageWords) {
      uint64_t  state = seed (count * (words / pageWords) + i / pageWords);
      for (size_t k = 0; k < pageWords; k++) { block[i + k] = next (&state); }
    }
    if (count % 4 == 3) { IOLog ("Gts7lPlatform: swap test: %u of %u MiB written\n", (count + 1) * chunk, wanted); }
  }
  if (count == 0) { IOLog ("Gts7lPlatform: swap test: NOT run, no memory to hold\n"); return; }
  IOLog ("Gts7lPlatform: swap test: holding %u of %u MiB\n", count * chunk, wanted);
  for (unsigned round = 1; round <= 20; round++) {
    uint64_t  pages = 0, wrong = 0, before, after;
    absolutetime_to_nanoseconds (mach_absolute_time (), &before);
    for (unsigned n = 0; n < count; n++) {
      for (size_t i = 0; i < words; i += pageWords, pages++) {
        uint64_t  state = seed (n * (words / pageWords) + i / pageWords), different = 0;
        for (size_t k = 0; k < pageWords; k++) { different |= blocks[n][i + k] ^ next (&state); }
        if ((different != 0) && (wrong++ < 8)) { IOLog ("Gts7lPlatform: swap test: page %llu is WRONG\n", pages); }
      }
    }
    absolutetime_to_nanoseconds (mach_absolute_time (), &after);
    vm_statistics64_data_t  swapped = {};
    mach_msg_type_number_t  size = HOST_VM_INFO64_COUNT;
    const bool              counted = vm_stats (&swapped, &size) == KERN_SUCCESS;
    IOLog ("Gts7lPlatform: swap test: round %u, %llu pages read back, %llu WRONG, %llu ms, %lld pages swapped out and %lld in since the start\n", round, pages, wrong,
           (after - before) / NSEC_PER_MSEC, counted ? static_cast<int64_t> (swapped.swapouts) : -1, counted ? static_cast<int64_t> (swapped.swapins) : -1);
    IOSleep (5000);
  }
  while (count > 0) { kmem_free_external (kernel_map, reinterpret_cast<vm_offset_t> (blocks[--count]), chunk << 20); }
  IOLog ("Gts7lPlatform: swap test: finished, the memory is free again\n");
}

static void PrepareSwap (void *, wait_result_t)
{
  // 上一次失败之后 15 秒内内核不会再试
  IOSleep (20000);
  for (int i = 0; (i < 120) && !HaveSwapFolder (); i++) { IOSleep (1000); }
  for (int i = 0; (i < 4) && (vm_num_swap_files == 0); i++) {
    thread_wakeup (reinterpret_cast<event_t> (&vm_swapfile_create_needed));
    IOSleep (2000);
    if (vm_num_swap_files == 0) { IOSleep (16000); }
  }
  IOLog ("Gts7lPlatform: %d swap files ready\n", vm_num_swap_files);
}

extern "C" void gts7l_swap_start (void)
{
  unsigned  wanted = 0;
  thread_t  thread;
  if (!PE_parse_boot_argn ("gts7l-swap", &wanted, sizeof (wanted)) || (wanted == 0)) { return; }
  if (kernel_thread_start (PrepareSwap, nullptr, &thread) == KERN_SUCCESS) { thread_deallocate (thread); }
  if (PE_parse_boot_argn ("gts7l-swap-test", &wanted, sizeof (wanted)) && (wanted != 0)
      && (kernel_thread_start (TestSwap, nullptr, &thread) == KERN_SUCCESS)) { thread_deallocate (thread); }
}
