// 交换文件。
//
// 内核在开机第一秒就想建交换文件，那时数据分区还没有挂载，失败后要等到第一次换出内存才会再试，那时内存已经很紧张。
// 这里等数据分区挂载后提醒内核，让它提前建好。文件由内核自己创建和管理，在 /private/var/vm。
//
// 启动参数 gts7l-swap=1 启用。要同时有 kern.swap_all_apps=1 和 vm_compressor=4，内核才会使用交换文件
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <sys/vnode.h>
extern int  vm_swapfile_create_needed;   // 只用它的地址，建文件的线程在上面等待
extern int  vm_num_swap_files;
void        gts7l_swap_start (void);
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
}
