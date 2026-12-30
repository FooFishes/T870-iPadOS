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

enum { DUMP = 1, TAIL = 2, SPLIT = 4 };
static const uint64_t first = 0xc027c000, window = 0x1c0000000, dump = 0x100000000, dumpEnd = 0x10ad00000, top = 0x280000000;
// 按给出的几段建表并启动，返回能分配的页数，拒绝启动时返回 0。usable 为 0 时按完整的表计算
static uint64_t boot(unsigned parts, uint64_t usable) {
  const uint64_t end = first + window;
  unsigned n = 0;
  memset(table, 0, sizeof table);
  if (parts & TAIL) { table[n++] = top; table[n++] = end - top; }
  if (parts & DUMP && parts & SPLIT) { table[n++] = dump + 0x5001000; table[n++] = dumpEnd - dump - 0x5001000; table[n++] = dump; table[n++] = 0x5001000; }
  else if (parts & DUMP) { table[n++] = dump; table[n++] = dumpEnd - dump; }
  tableSize = 8 * (n + 4) * (parts != 0);         // 后面还有空着的项
  gPhysBase = first; mem_size = window; memory_hole_count = 0; memory_hole_bytes = 0;
  boot_args args = {window, usable ? usable : window - (dumpEnd - dump) - (end - top), 0xc4000000};
  if (setjmp(stopped)) return 0;
  arm_vm_find_memory_holes(&args);
  return (window - memory_hole_bytes) / PAGE_SIZE;
}

int main(void) {
  for (int named = 0; named < 2; named++) {       // 没有登记区间时，单靠总量也要能发现
    reserved[0] = dump; reserved[1] = dumpEnd; reserved[2] = top; reserved[3] = UINT64_MAX;
    reservedSize = named ? sizeof reserved : 0;
    CHECK(boot(DUMP | TAIL, 0) == 447521 && boot(DUMP | TAIL | SPLIT, 0) == 447521);
    CHECK(!boot(0, 0) && !boot(DUMP, 0) && !boot(TAIL, 0));
  }
  // 反过来，总量也跟着错时，靠登记的区间发现
  const uint64_t whole = window;
  CHECK(!boot(DUMP, whole - (dumpEnd - dump)) && !boot(TAIL, whole - (first + window - top)) && !boot(0, whole));
  CHECK(!arm_vm_memory_covered(dump, dumpEnd));   // 空表时不会误报已经覆盖
  // 首尾各差一页
  CHECK(boot(DUMP | TAIL, 0) && arm_vm_memory_covered(dump, dumpEnd) && !arm_vm_memory_covered(dump - PAGE_SIZE, dumpEnd) && !arm_vm_memory_covered(dump, dumpEnd + PAGE_SIZE));
  CHECK(arm_vm_memory_covered(first + window, UINT64_MAX) && arm_vm_memory_covered(0, first));   // 窗口以外的与内核无关
  printf("%s：%d 项检查，%d 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
