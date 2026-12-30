//
// 双系统选择程序的入口。它附在安卓内核后面，安卓内核的第一条指令被换成跳到这里。
// 三星引导器交接时的状态：EL1，MMU 和缓存关闭，中断屏蔽，x0 设备树，x1 内存起点，x2 内核偏移，x3 为 0。
// 离开时原样恢复这些寄存器，所以后面的系统看到的和直接启动时一样（只有 x16、x17 不同，它们本来就是临时寄存器）。
//
// SPDX-License-Identifier: MIT
//
  .section .head, "ax"
  .globl _start
_start:
  b     Enter
  .long 0
  .globl gImage
gImage:                         // struct image，由 build.py 填写
  .ascii "GTS7DUAL"
  .space 48
#ifdef QEMU_TEST                // 这一项不由 build.py 填写，verify.py 用它拒绝测试版
  .long 1
#else
  .long 0
#endif
  .long 0                       // android_room，由 build.py 填写

Enter:
  // 缓存关闭时直接写内存。如果缓存里还留着没写回的旧内容，它以后会盖掉我们写的，所以动手之前先清干净
  adr   x16, _start
  adrp  x17, gStackTop
  add   x17, x17, :lo12:gStackTop
1:
  dc    civac, x16
  add   x16, x16, #64
  cmp   x16, x17
  b.lo  1b
  dsb   sy
  adr   x17, gSaved
  stp   x0, x1, [x17]
  stp   x2, x3, [x17, #16]
  stp   x4, x5, [x17, #32]
  stp   x6, x7, [x17, #48]
  stp   x8, x9, [x17, #64]
  stp   x10, x11, [x17, #80]
  stp   x12, x13, [x17, #96]
  stp   x14, x15, [x17, #112]
  stp   x18, x19, [x17, #128]
  stp   x20, x21, [x17, #144]
  stp   x22, x23, [x17, #160]
  stp   x24, x25, [x17, #176]
  stp   x26, x27, [x17, #192]
  stp   x28, x29, [x17, #208]
  mov   x16, sp
  stp   x30, x16, [x17, #224]
  mrs   x16, vbar_el1
  str   x16, [x17, #240]
  adr   x16, Vectors
  msr   vbar_el1, x16
  isb
  adrp  x16, gStackTop
  add   x16, x16, :lo12:gStackTop
  mov   sp, x16
  mov   x29, xzr
  mov   x0, x17
  bl    StageMain

// x0 是要跳去的地址。此前写过的内容可能还留有旧的指令缓存
Leave:
  mov   x16, x0
  adr   x17, gSaved
  ldr   x0, [x17, #240]
  msr   vbar_el1, x0
  dsb   sy
  ic    iallu
  dsb   sy
  isb
  ldp   x30, x0, [x17, #224]
  mov   sp, x0
  ldp   x0, x1, [x17]
  ldp   x2, x3, [x17, #16]
  ldp   x4, x5, [x17, #32]
  ldp   x6, x7, [x17, #48]
  ldp   x8, x9, [x17, #64]
  ldp   x10, x11, [x17, #80]
  ldp   x12, x13, [x17, #96]
  ldp   x14, x15, [x17, #112]
  ldp   x18, x19, [x17, #128]
  ldp   x20, x21, [x17, #144]
  ldp   x22, x23, [x17, #160]
  ldp   x24, x25, [x17, #176]
  ldp   x26, x27, [x17, #192]
  ldp   x28, x29, [x17, #208]
  br    x16

// 选择程序自己出错时不停在原地：记下原因，直接启动安卓
Rescue:
  adrp  x16, gStackTop
  add   x16, x16, :lo12:gStackTop
  mov   sp, x16
  mrs   x0, esr_el1
  mrs   x1, elr_el1
  mrs   x2, far_el1
  bl    StageRescue
  b     Leave

  .balign 2048
Vectors:
  .rept 16
  .balign 128
  b     Rescue
  .endr
  .balign 128

  .balign 8
  .globl gSaved
gSaved:
  .space 248
