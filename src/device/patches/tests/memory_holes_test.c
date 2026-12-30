// memory-holes.patch 里读取保留内存表的部分，用与真机相同的布局检查
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t pmap_paddr_t;
typedef int DTEntry;
typedef struct { uint64_t memSize, memSizeActual, topOfKernelData; } boot_args;
enum { kSuccess = 0, PAGE_SIZE = 16384, PAGE_MASK = PAGE_SIZE - 1, MEMORY_HOLES = 64 };
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
static struct { pmap_paddr_t base, end; } memory_holes[MEMORY_HOLES];
static unsigned int memory_hole_count;
static uint64_t memory_hole_bytes, gPhysBase, mem_size;

static uint64_t table[64], reserved[4];
static unsigned tableSize, reservedSize;
static jmp_buf stopped;
static int SecureDTLookupEntry(void *from, const char *path, DTEntry *entry) { (void)from; (void)path; *entry = 1; return kSuccess; }
static int SecureDTGetProperty(DTEntry entry, const char *name, void const **data, unsigned *size) {
  const bool list = !strcmp(name, "darwinboot-memory-excluded");
  (void)entry;
  *data = list ? table : reserved; *size = list ? tableSize : reservedSize;
  return *size ? kSuccess : 1;
}
static void panic(const char *format, ...) { (void)format; longjmp(stopped, 1); }
#include "memory-holes.inc"

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

enum { DUMP = 1, TAIL = 2, SPLIT = 4, TAIL_INSIDE_DUMP = 8, TAIL_LATE = 16 };
static const uint64_t first = 0xc027c000, window = 0x1c0000000, dump = 0x100000000, dumpEnd = 0x10ad00000, top = 0x280000000;
static const uint64_t missing = 0x1c0000000 - (0x10ad00000 - 0x100000000) - 0x27c000;   // 完整的表剩下的字节数
// 按给出的几段建表并启动，返回能分配的页数，拒绝启动时返回 0
static uint64_t boot(unsigned parts, uint64_t usable) {
  const uint64_t end = first + window, rest = end - top;
  unsigned n = 0;
  memset(table, 0, sizeof table);
  if (parts & TAIL) { table[n++] = top; table[n++] = rest; }
  if (parts & TAIL_INSIDE_DUMP) { table[n++] = dump + PAGE_SIZE; table[n++] = rest; }
  if (parts & TAIL_LATE) { table[n++] = top + PAGE_SIZE; table[n++] = rest; }
  if (parts & DUMP && parts & SPLIT) { table[n++] = dump + 0x5001000; table[n++] = dumpEnd - dump - 0x5001000; table[n++] = dump; table[n++] = 0x5001000; }
  else if (parts & DUMP) { table[n++] = dump; table[n++] = dumpEnd - dump; }
  tableSize = 8 * (n + 4) * (parts != 0);         // 后面还有空着的项
  gPhysBase = first; mem_size = window; memory_hole_count = 0; memory_hole_bytes = 0;
  boot_args args = {window, usable, 0xc4000000};
  if (setjmp(stopped)) return 0;
  arm_vm_find_memory_holes(&args);
  return (window - memory_hole_bytes) / PAGE_SIZE;
}

int main(void) {
  reserved[0] = dump; reserved[1] = dumpEnd; reserved[2] = top; reserved[3] = UINT64_MAX;
  reservedSize = sizeof reserved;
  CHECK(boot(DUMP | TAIL, missing) == 447521 && boot(DUMP | TAIL | SPLIT, missing) == 447521);
  // 少一段；尾段放进转储区，各段长度之和不变；尾段晚一页
  static const unsigned wrong[] = {0, DUMP, TAIL, DUMP | TAIL_INSIDE_DUMP, DUMP | TAIL_LATE};
  for (unsigned i = 0; i < sizeof wrong / sizeof *wrong; i++) {
    CHECK(!boot(wrong[i], missing));
    CHECK(!boot(wrong[i], window));                // 总量也跟着错时，靠登记的区间发现
  }
  CHECK(!boot(DUMP | TAIL, 0));                    // 引导程序没有给出总量
  // 只靠总量也能发现。登记的区间换成与表无关的一段，让它不起作用
  reserved[0] = 0; reserved[1] = 0x1000; reservedSize = 16;
  CHECK(boot(DUMP | TAIL, missing) == 447521);
  for (unsigned i = 0; i < sizeof wrong / sizeof *wrong; i++) CHECK(!boot(wrong[i], missing));
  // 登记的区间缺失、截断、颠倒时拒绝
  reserved[0] = dump; reserved[1] = dumpEnd; reserved[2] = top;
  reservedSize = 0; CHECK(!boot(DUMP | TAIL, missing));
  reservedSize = 24; CHECK(!boot(DUMP | TAIL, missing));
  reserved[0] = dumpEnd; reserved[1] = dump; reservedSize = 32; CHECK(!boot(DUMP | TAIL, missing));
  // 首尾各差一页；窗口以外的与内核无关
  reserved[0] = dump; reserved[1] = dumpEnd;
  CHECK(boot(DUMP | TAIL, missing) && arm_vm_memory_covered(dump, dumpEnd) && !arm_vm_memory_covered(dump - PAGE_SIZE, dumpEnd) && !arm_vm_memory_covered(dump, dumpEnd + PAGE_SIZE));
  CHECK(arm_vm_memory_covered(first + window, UINT64_MAX) && arm_vm_memory_covered(0, first));
  memory_hole_count = 0; CHECK(!arm_vm_memory_covered(dump, dumpEnd));
  printf("%s：%d 项检查，%d 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
