/* 全部内容放在一段里，包括清零的数据和栈，这样写进镜像的就是运行时的样子。
   基址为 0；代码只用相对寻址，build.py 会检查没有需要重定位的内容。 */
ENTRY(_start)
SECTIONS
{
  .stage 0 : {
    KEEP(*(.head))
    *(.text .text.*)
    *(.rodata .rodata.*)
    . = ALIGN(16);
    *(.data .data.*)
    . = ALIGN(4096);
    *(.bss .bss.* COMMON)
    . = ALIGN(4096);
    . += 0x4000;
    gStackTop = .;
  }
  /* 链接器自己加的，不进镜像 */
  .dynsym : { *(.dynsym) }
  .dynstr : { *(.dynstr) }
  .hash : { *(.hash) }
  .gnu.hash : { *(.gnu.hash) }
  .dynamic : { *(.dynamic) }
  .rela.dyn : { *(.rela.dyn) }
  /DISCARD/ : { *(.comment) *(.note.*) *(.eh_frame*) *(.ARM.*) }
}
