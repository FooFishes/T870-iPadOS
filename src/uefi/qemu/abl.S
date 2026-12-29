//
// 模仿真机在内核启动前后的环境：
//   三星 ABL 的交接：EL1、MMU 和缓存关闭、x0 为设备树地址，跳到载入内核的位置
//   高通 hypervisor 的行为：从核由 PSCI CPU_ON 唤醒后从 EL1 开始运行
// QEMU 的 PSCI 会让从核停在 EL2，所以在 EL2 拦截 SMC，先切到 EL1 再跳到内核给的入口。
//
  .macro enter_el1_setup
  mov   x9, #(1 << 31)          // HCR_EL2.RW：EL1 使用 AArch64
  orr   x9, x9, #(1 << 19)      // HCR_EL2.TSC：拦截 EL1 的 SMC
  msr   hcr_el2, x9
  mov   x9, #3                  // EL1 可以访问物理计数器和定时器
  msr   cnthctl_el2, x9
  msr   cntvoff_el2, xzr
  mrs   x9, ICC_SRE_EL2
  orr   x9, x9, #0xf            // EL1 使用 GICv3 系统寄存器
  msr   ICC_SRE_EL2, x9
  isb
  mov   x9, #0x33ff
  msr   cptr_el2, x9            // 不拦截浮点指令
  adr   x9, vectors
  msr   vbar_el2, x9
  movz  x9, #0x0800
  movk  x9, #0x30d0, lsl #16    // SCTLR_EL1 的复位值，MMU 和缓存关闭
  msr   sctlr_el1, x9
  mov   x9, #0x3c5              // EL1h，屏蔽所有异常
  msr   spsr_el2, x9
  .endm

  .text
  .globl _start
_start:
  enter_el1_setup
#ifdef UFS
  // 真机的引导程序交出控制时 UFS 链路已经建立。这里对 QEMU 的 PCI UFS 控制器做同样的事：
  // 把 BAR 放到 0x10000000，使能控制器并建立链路
  ldr   x9, =0x4010028000       // PCI 配置空间，0 号总线 5 号设备
  ldr   w10, =0x10000000
  str   w10, [x9, #0x10]
  mov   w10, #6                 // 内存访问和总线主控
  strh  w10, [x9, #4]
  dsb   sy
  ldr   x9, =0x10000000
  mov   w10, #1
  str   w10, [x9, #0x34]        // HCE
1:
  ldr   w10, [x9, #0x30]
  tbz   w10, #3, 1b             // HCS.UCRDY
  mov   w10, #0x16              // DME_LINK_STARTUP
  str   w10, [x9, #0x90]
#endif
  ldr   x9, =KERNEL
  msr   elr_el2, x9
  ldr   x0, =DEVICE_TREE
  mov   x1, xzr
  mov   x2, xzr
  mov   x3, xzr
  eret

// 从核入口：x0 指向 { 内核入口, 参数 }
secondary:
  enter_el1_setup
  ldp   x9, x0, [x0]
  msr   elr_el2, x9
  eret

// EL1 的 SMC。被拦截的 SMC 要自己跳过
smc_from_el1:
  msr   tpidr_el2, x9
  mrs   x9, esr_el2
  lsr   x9, x9, #26
  cmp   x9, #0x17
  b.ne  .                       // 不是 SMC，停在这里便于发现
  mrs   x9, elr_el2
  add   x9, x9, #4
  msr   elr_el2, x9
  movz  w9, #0x0003
  movk  w9, #0xc400, lsl #16    // PSCI CPU_ON
  cmp   x0, x9
  b.eq  1f
  mrs   x9, tpidr_el2
  smc   #0
  eret
1:
  and   x0, x1, #7
  adr   x9, slots
  add   x9, x9, x0, lsl #4
  stp   x2, x3, [x9]
  movz  w0, #0x0003
  movk  w0, #0xc400, lsl #16
  adr   x2, secondary
  mov   x3, x9
  smc   #0
  ldp   x2, x3, [x9]
  mrs   x9, tpidr_el2
  eret

  .balign 2048
vectors:
  .rept 8
  .balign 128
  b     .
  .endr
  .balign 128
  b     smc_from_el1
  .rept 7
  .balign 128
  b     .
  .endr

  .balign 16
slots:
  .space 8 * 16
