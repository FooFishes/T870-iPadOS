// 交换文件。
//
// 内核在开机第一秒就想建交换文件，那时数据分区还没有挂载，失败后要等到第一次换出内存才会再试，那时内存已经很紧张。
// 这里等数据分区挂载后提醒内核，让它提前建好。文件由内核自己创建和管理，在 /private/var/vm。
//
// 启动参数
//   gts7l-swap=1            启用。要同时有 kern.swap_all_apps=1 和 vm_compressor=4，内核才会使用交换文件
//   gts7l-swap-test=<MiB>   只用于测试：从空闲内存里拿走这么多，两分钟以后还回去，等于换成一台内存更小的平板。
//                           iPadOS 只换出应用的内存（kern.swap_all_apps），驱动自己占的内存从来不换出，
//                           所以这期间要打开几个应用。每 10 秒写出从测试开始起换出、换入了多少页；一直是 0 就是没有用到交换文件。
//                           它只说明交换文件有没有用到，不能说明换回来的数据对不对，也不能说明用起来卡不卡
//   gts7l-swap-test-at=<秒> 开机多久以后开始测试，默认 90
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <mach/host_info.h>
#include <mach/vm_statistics.h>
#include <sys/vnode.h>
extern int       vm_swapfile_create_needed;   // 只用它的地址，建文件的线程在上面等待
extern int       vm_num_swap_files;
extern unsigned  vm_page_free_count, vm_page_free_min;
extern uint32_t  vm_page_donate_count;        // 还没有压缩的、可以换出的页
extern uint32_t  c_late_swapout_count;        // 压缩以后等着换出的段
struct vm_page   *vm_page_grab (void);
void             vm_page_release (struct vm_page *page, boolean_t queuesLocked);
void             gts7l_swap_start (void);
}

constexpr unsigned  perMiB = (1u << 20) / PAGE_MAX_SIZE;

static bool HaveSwapFolder ()
{
  vnode_t        folder  = nullptr;
  vfs_context_t  context = vfs_context_kernel ();
  if (vnode_lookup ("/private/var/vm", 0, &folder, context) != 0) { return false; }
  const bool  writable = !vnode_vfsisrdonly (folder);
  vnode_put (folder);
  return writable;
}

static void ReportSwap (unsigned taken)   // 页数
{
  static uint64_t         outBefore, inBefore;
  static unsigned         calls, countingFrom;     // 从第几次起有数，0 表示一直读不到
  vm_statistics64_data_t  now = {};
  mach_msg_type_number_t  size = HOST_VM_INFO64_COUNT;
  calls++;
  if (vm_stats (&now, &size) != KERN_SUCCESS) { IOLog ("Gts7lPlatform: swap test: the counters cannot be read\n"); return; }
  if (!countingFrom) {
    countingFrom = calls;
    outBefore = now.swapouts;
    inBefore = now.swapins;
    IOLog ("Gts7lPlatform: swap test: begins, %llu pages were swapped out and %llu in before\n", outBefore, inBefore);
  }
  IOLog ("Gts7lPlatform: swap test: %u pages (%u MiB) taken, %u MiB free; %llu pages swapped out and %llu in since the test began%s; %u pages and %u segments may be swapped out\n",
         taken, taken / perMiB, static_cast<unsigned> (ptoa_64 (vm_page_free_count) >> 20), now.swapouts - outBefore, now.swapins - inBefore,
         countingFrom > 1 ? " or later, the first counts could not be read" : "", vm_page_donate_count, c_late_swapout_count);
}

static void TestSwap (void *, wait_result_t)
{
  constexpr unsigned  most = 64 * perMiB;      // 每 0.1 秒最多拿这么多，不长时间占住一个核心
  unsigned            wanted = 0, at = 90, taken = 0;
  PE_parse_boot_argn ("gts7l-swap-test", &wanted, sizeof (wanted));
  PE_parse_boot_argn ("gts7l-swap-test-at", &at, sizeof (at));
  wanted = min (wanted, 6144u) * perMiB;
  struct vm_page  **pages = IONewZero (struct vm_page *, wanted);
  if (pages == nullptr) { IOLog ("Gts7lPlatform: swap test: NOT run, no memory for the list\n"); return; }
  uint64_t  uptime;
  absolutetime_to_nanoseconds (mach_absolute_time (), &uptime);
  if (uptime / NSEC_PER_SEC < at) { IOSleep ((at - static_cast<unsigned> (uptime / NSEC_PER_SEC)) * 1000); }
  ReportSwap (0);
  for (unsigned tenth = 1; tenth <= 1200; tenth++) {
    // 拿到刚好低于 vm_page_free_min 为止：这时内核会叫醒回收线程，腾出来以后再接着拿。别人始终还有保留的页可用
    const unsigned  stop = min (wanted, taken + most);
    while ((taken < stop) && (vm_page_free_count >= vm_page_free_min) && ((pages[taken] = vm_page_grab ()) != nullptr)) { taken++; }
    IOSleep (100);
    if (tenth % 100 == 0) { ReportSwap (taken); }
  }
  for (unsigned i = 0; i < taken; i++) { vm_page_release (pages[i], false); }
  IODelete (pages, struct vm_page *, wanted);
  IOLog ("Gts7lPlatform: swap test: %s, %u of %u pages were taken and are given back\n", taken ? "finished" : "NOT run, no memory was free", taken, wanted);
  ReportSwap (0);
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
