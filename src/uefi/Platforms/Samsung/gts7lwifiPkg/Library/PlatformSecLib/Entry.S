//
// 进入 SEC 的第一段代码。
// 上游的 _ModuleEntryPoint 随后会改写 x0，而 x0 是 ABL 传入的设备树地址，所以必须在这里保存。
// 此时 MMU 和数据缓存都是关闭的，写入直接到达内存。
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//
#include <AsmMacroLib.h>
#include <BootInputs.h>

ASM_FUNC (PlatformAssemblyInitialize)
  adrp  x1, ASM_PFX (gBootDeviceTree)
  add   x1, x1, :lo12:ASM_PFX (gBootDeviceTree)
  str   x0, [x1]

  // 清空日志。只能在这里做：之后每个模块的 DebugLib 都会调用 SerialPortInitialize
  MOV64 (x1, RAMOOPS_CONSOLE_BASE)
  MOV32 (w2, RAMOOPS_SIGNATURE)
  stp   w2, wzr, [x1]
  str   wzr, [x1, #8]
  dsb   sy
  ret

  .data
  .balign 8
  .globl ASM_PFX (gBootDeviceTree)
ASM_PFX (gBootDeviceTree):
  .quad 0
