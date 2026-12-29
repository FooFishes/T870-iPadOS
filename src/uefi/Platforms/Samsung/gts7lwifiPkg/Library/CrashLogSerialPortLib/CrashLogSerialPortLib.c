/** @file
  固件日志：写入内核的 ramoops console 段，同时显示在屏幕上。

  ramoops 的内容在重启后仍然保留，Android 和 TWRP 会把它导出为 /sys/fs/pstore/console-ramoops-0。
  屏幕写满后从顶部继续，只清除即将写入的一行，之前的内容仍可看到。

  每个模块各自链接一份本库，所以游标保存在共享内存里，而不是全局变量里。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <Uefi.h>
#include <BootInputs.h>
#include <Library/ArmLib.h>
#include <Library/PcdLib.h>
#include <Library/SerialPortLib.h>

// 字形使用 SiliciumPkg 的 5x12 字体；它没有放在公共头文件目录里
#include <../Library/FrameBufferSerialPortLib/Font.h>

// Linux fs/pstore/ram_core.c 的 struct persistent_ram_buffer
typedef struct {
  UINT32  Signature;
  UINT32  Start;
  UINT32  Size;
  UINT8   Data[];
} RAMOOPS_ZONE;

#define ZONE_CAPACITY  (RAMOOPS_CONSOLE_SIZE - OFFSET_OF (RAMOOPS_ZONE, Data))

typedef struct {
  UINT32  Magic;
  UINT32  Column;
  UINT32  Row;
} SCREEN_CURSOR;

#define CURSOR_MAGIC  0x30373854
#define SCREEN_BASE   0x9C000000ULL
#define SCREEN_SIZE   0x02400000ULL
#define SCREEN_WIDTH  FixedPcdGet32 (PcdFrameBufferWidth)
#define SCREEN_LINES  FixedPcdGet32 (PcdFrameBufferHeight)

#define SCALE         3
#define GLYPH_WIDTH   5
#define GLYPH_HEIGHT  12
#define CELL_WIDTH    ((GLYPH_WIDTH + 1) * SCALE)
#define CELL_HEIGHT   ((GLYPH_HEIGHT + 1) * SCALE)
#define COLUMNS       (SCREEN_WIDTH / CELL_WIDTH)
#define ROWS          (SCREEN_LINES / CELL_HEIGHT)

STATIC CONST UINT64  mGlyphs[] = GLYPH_FONT;

STATIC
volatile RAMOOPS_ZONE *
Zone (
  VOID
  )
{
  return (volatile RAMOOPS_ZONE *)(UINTN)RAMOOPS_CONSOLE_BASE;
}

STATIC
volatile SCREEN_CURSOR *
Cursor (
  VOID
  )
{
  return (volatile SCREEN_CURSOR *)(UINTN)(SCREEN_BASE + SCREEN_SIZE - 16);
}

STATIC
VOID
LogByte (
  IN UINT8  Byte
  )
{
  volatile RAMOOPS_ZONE  *Log = Zone ();
  UINT32                 Start = Log->Start;

  if ((Log->Signature != RAMOOPS_SIGNATURE) || (Start >= ZONE_CAPACITY)) {
    return;
  }

  Log->Data[Start] = Byte;
  Log->Start       = (Start + 1 == ZONE_CAPACITY) ? 0 : Start + 1;
  if (Log->Size < ZONE_CAPACITY) {
    Log->Size = Log->Size + 1;
  }
}

STATIC
VOID
ClearRow (
  IN UINT32  Row
  )
{
  volatile UINT32  *Pixel = (volatile UINT32 *)(UINTN)SCREEN_BASE + (UINTN)Row * CELL_HEIGHT * SCREEN_WIDTH;
  UINTN            Count  = (UINTN)CELL_HEIGHT * SCREEN_WIDTH;

  while (Count-- != 0) {
    *Pixel++ = 0;
  }
}

STATIC
VOID
NextRow (
  IN OUT volatile SCREEN_CURSOR  *Position
  )
{
  Position->Column = 0;
  Position->Row    = (Position->Row + 1 >= ROWS) ? 0 : Position->Row + 1;
  ClearRow (Position->Row);
}

STATIC
VOID
DrawGlyph (
  IN UINT32  Column,
  IN UINT32  Row,
  IN UINT64  Glyph
  )
{
  volatile UINT32  *Origin = (volatile UINT32 *)(UINTN)SCREEN_BASE + (UINTN)Row * CELL_HEIGHT * SCREEN_WIDTH + Column * CELL_WIDTH;
  UINT32           X;
  UINT32           Y;
  UINT32           Bits;

  // 高 32 位是上半部分 6 行，低 32 位是下半部分，每行 5 位，最低位在左
  for (Y = 0; Y < GLYPH_HEIGHT * SCALE; Y++) {
    Bits = (Y / SCALE < 6) ? (UINT32)(Glyph >> 32) : (UINT32)Glyph;
    Bits >>= ((Y / SCALE) % 6) * GLYPH_WIDTH;
    for (X = 0; X < GLYPH_WIDTH * SCALE; X++) {
      Origin[(UINTN)Y * SCREEN_WIDTH + X] = ((Bits >> (X / SCALE)) & 1) ? 0xFFFFFFFF : 0;
    }
  }
}

STATIC
VOID
ScreenByte (
  IN UINT8  Byte
  )
{
  volatile SCREEN_CURSOR  *Position = Cursor ();

  if ((Position->Magic != CURSOR_MAGIC) || (Position->Column >= COLUMNS) || (Position->Row >= ROWS)) {
    Position->Magic  = CURSOR_MAGIC;
    Position->Column = 0;
    Position->Row    = 0;
    ClearRow (0);
  }

  if (Byte == '\n') {
    NextRow (Position);
  } else if (Byte == '\r') {
    Position->Column = 0;
  } else if ((Byte >= ' ') && (Byte - ' ' < ARRAY_SIZE (mGlyphs))) {
    DrawGlyph (Position->Column, Position->Row, mGlyphs[Byte - ' ']);
    if (++Position->Column >= COLUMNS) {
      NextRow (Position);
    }
  }
}

/**
  每个模块的 DebugLib 都会调用，所以不能在这里清空日志；清空由 PlatformSecLib 的入口完成。
**/
RETURN_STATUS
EFIAPI
SerialPortInitialize (
  VOID
  )
{
  return RETURN_SUCCESS;
}

UINTN
EFIAPI
SerialPortWrite (
  IN UINT8  *Buffer,
  IN UINTN  NumberOfBytes
  )
{
  BOOLEAN  Interrupts;
  UINTN    Index;

  if (Buffer == NULL) {
    return 0;
  }

  Interrupts = ArmGetInterruptState ();
  if (Interrupts) {
    ArmDisableInterrupts ();
  }

  // 先写内存，屏幕部分出错时日志仍然完整
  for (Index = 0; Index < NumberOfBytes; Index++) {
    LogByte (Buffer[Index]);
  }

  ArmDataSynchronizationBarrier ();
  for (Index = 0; Index < NumberOfBytes; Index++) {
    ScreenByte (Buffer[Index]);
  }

  ArmDataSynchronizationBarrier ();
  if (Interrupts) {
    ArmEnableInterrupts ();
  }

  return NumberOfBytes;
}

UINTN
EFIAPI
SerialPortRead (
  OUT UINT8  *Buffer,
  IN  UINTN  NumberOfBytes
  )
{
  return 0;
}

BOOLEAN
EFIAPI
SerialPortPoll (
  VOID
  )
{
  return FALSE;
}

RETURN_STATUS
EFIAPI
SerialPortSetControl (
  IN UINT32  Control
  )
{
  return RETURN_UNSUPPORTED;
}

RETURN_STATUS
EFIAPI
SerialPortGetControl (
  OUT UINT32  *Control
  )
{
  return RETURN_UNSUPPORTED;
}

RETURN_STATUS
EFIAPI
SerialPortSetAttributes (
  IN OUT UINT64              *BaudRate,
  IN OUT UINT32              *ReceiveFifoDepth,
  IN OUT UINT32              *Timeout,
  IN OUT EFI_PARITY_TYPE     *Parity,
  IN OUT UINT8               *DataBits,
  IN OUT EFI_STOP_BITS_TYPE  *StopBits
  )
{
  return RETURN_UNSUPPORTED;
}
