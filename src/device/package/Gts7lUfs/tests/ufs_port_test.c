// UfsPort 的电脑端测试，用模拟的控制器。编译运行：
//   clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -pthread -I.. ufs_port_test.c ../UfsPort.c ../UfsCore.c -o /tmp/t && /tmp/t
//
// 模拟的控制器在收到请求时记下命令页和数据的内容，完成时核对：期间有任何一个字节变了，就是归属出了错。
#include "UfsPort.h"
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

enum { BLOCK = 4096, DISK = 4096, RECORD_FIRST = 3000, RECORD_BLOCKS = 64, DATA_FIRST = 100, DATA_BLOCKS = 2000 };
#define PAGE0 0xc1000000ull
#define PAGE1 0xc2000000ull
#define DATA0 0xc3000000ull
#define DATA1 0xc4000000ull
#define TIMEOUT 2000000u

static _Alignas(4096) uint8_t page0[4096], page1[4096], data0[UFS_MAX_TRANSFER], data1[RECORD_BLOCKS * BLOCK];
static uint8_t disk[DISK][BLOCK];

struct flight { bool busy; uint64_t due; uint8_t descriptor[32], page[4096], data[UFS_MAX_TRANSFER]; };
static struct model {
  uint32_t regs[64];
  uint64_t clock;
  uint64_t delay;             // 每条命令的用时，微秒
  bool stuck[2];              // 这个槽的请求永远不完成
  bool no_result[2];          // 门铃清了，但完成状态没有写回
  unsigned answer_busy, answer_abort, answer_attention, never_ready;
  unsigned rings[2], completed, violations, flushes;
  struct flight flight[2];
  void (*hook)(void);         // 等待期间别的线程做的事
} m;
static struct ufs_port port;
static pthread_mutex_t modelLock = PTHREAD_MUTEX_INITIALIZER;
static bool threaded;

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint8_t *memory(uint64_t pa) {
  if (pa >= PAGE0 && pa < PAGE0 + 4096) return page0 + (pa - PAGE0);
  if (pa >= PAGE1 && pa < PAGE1 + 4096) return page1 + (pa - PAGE1);
  if (pa >= DATA0 && pa < DATA0 + sizeof data0) return data0 + (pa - DATA0);
  if (pa >= DATA1 && pa < DATA1 + sizeof data1) return data1 + (pa - DATA1);
  abort();
}
static uint8_t *page_of(const uint8_t *descriptor) { return memory((le32(descriptor + 16) | (uint64_t)le32(descriptor + 20) << 32) - UFS_REQUEST_OFFSET); }

static void compare(unsigned slot) {
  struct flight *f = &m.flight[slot];
  const uint8_t *page = page_of(f->descriptor);
  if (memcmp(page0 + 32 * slot, f->descriptor, 32) || memcmp(page + UFS_REQUEST_OFFSET, f->page + UFS_REQUEST_OFFSET, 4096 - UFS_REQUEST_OFFSET)) m.violations++;
  uint32_t length = be32(f->page + UFS_REQUEST_OFFSET + 12);
  if (length && memcmp(memory(le32(f->page + UFS_PRDT_OFFSET)), f->data, length)) m.violations++;
}

static void complete(unsigned slot) {
  struct flight *f = &m.flight[slot];
  uint8_t *page = page_of(f->descriptor), *upiu = page + UFS_REQUEST_OFFSET, *r = page + UFS_RESPONSE_OFFSET;
  compare(slot);
  uint8_t status = 0, sense = 0;
  if (m.never_ready || m.answer_busy) { status = 0x08; if (m.answer_busy) m.answer_busy--; }
  else if (m.answer_attention) { m.answer_attention--; status = 2; sense = 6; }
  else if (m.answer_abort) { m.answer_abort--; status = 2; sense = 0x0b; }
  uint32_t lba = be32(upiu + 18), length = be32(upiu + 12);
  if (!status && upiu[16] == UFS_OP_WRITE_10) memcpy(disk[lba], memory(le32(page + UFS_PRDT_OFFSET)), length);
  if (!status && upiu[16] == UFS_OP_READ_10) memcpy(memory(le32(page + UFS_PRDT_OFFSET)), disk[lba], length);
  if (!status && upiu[16] == UFS_OP_SYNCHRONIZE_CACHE_10) m.flushes++;
  memset(r, 0, UFS_RESPONSE_SIZE);
  r[0] = upiu[0] ? 0x21 : 0x20; r[2] = upiu[2]; r[3] = upiu[3]; r[7] = status;
  if (sense) { r[11] = 20; r[33] = 18; r[34] = 0x70; r[36] = sense; }
  if (!m.no_result[slot]) page0[32 * slot + 8] = 0;
  f->busy = false;
  m.completed++;
  __atomic_and_fetch(&m.regs[UFS_REG_UTRLDBR / 4], ~(1u << slot), __ATOMIC_SEQ_CST);
}

static void run_device(void) {
  for (unsigned slot = 0; slot < 2; slot++)
    if (m.flight[slot].busy && !m.stuck[slot] && __atomic_load_n(&m.clock, __ATOMIC_SEQ_CST) >= m.flight[slot].due && (m.regs[UFS_REG_UTRLRSR / 4] & 1)) complete(slot);
}

static uint32_t op_read(void *context, uint32_t offset) {
  (void)context;
  if (threaded) return __atomic_load_n(&m.regs[offset / 4], __ATOMIC_SEQ_CST);
  run_device();
  return m.regs[offset / 4];
}
static void op_write(void *context, uint32_t offset, uint32_t value) {
  (void)context;
  if (threaded) pthread_mutex_lock(&modelLock);
  if (offset == UFS_REG_UTRLDBR) {
    for (unsigned slot = 0; slot < 2; slot++) if (value >> slot & 1) {
      struct flight *f = &m.flight[slot];
      if (f->busy) m.violations++; // 上一条还没完成就又敲门铃
      memcpy(f->descriptor, page0 + 32 * slot, 32);
      memcpy(f->page, page_of(f->descriptor), 4096);
      const struct flight *other = &m.flight[!slot];
      if (other->busy && other->page[UFS_REQUEST_OFFSET + 3] == f->page[UFS_REQUEST_OFFSET + 3]) m.violations++; // 设备分不清两条命令
      uint32_t length = be32(f->page + UFS_REQUEST_OFFSET + 12);
      if (length) memcpy(f->data, memory(le32(f->page + UFS_PRDT_OFFSET)), length);
      f->busy = true; f->due = __atomic_load_n(&m.clock, __ATOMIC_SEQ_CST) + m.delay; m.rings[slot]++;
      __atomic_or_fetch(&m.regs[offset / 4], 1u << slot, __ATOMIC_SEQ_CST);
    }
  } else if (offset == UFS_REG_IS) __atomic_and_fetch(&m.regs[offset / 4], ~value, __ATOMIC_SEQ_CST);
  else __atomic_store_n(&m.regs[offset / 4], value, __ATOMIC_SEQ_CST);
  if (threaded) pthread_mutex_unlock(&modelLock);
}
static uint64_t op_now(void *context) { (void)context; return threaded ? __atomic_add_fetch(&m.clock, 1, __ATOMIC_SEQ_CST) : ++m.clock; }
static void op_wait(void *context, uint32_t microseconds) {
  (void)context;
  if (threaded) { sched_yield(); return; }
  m.clock += microseconds;
  void (*hook)(void) = m.hook;
  m.hook = 0;
  if (hook) hook();
}
static const struct ufs_port_ops ops = {op_read, op_write, op_now, op_wait};

static void fresh(void) {
  memset(&m, 0, sizeof m); memset(&port, 0, sizeof port); memset(disk, 0, sizeof disk);
  m.regs[UFS_REG_CAP / 4] = 0x1f; m.delay = 150;
  port.ops = &ops;
  port.normal = (struct ufs_slot){.page = page0, .page_pa = PAGE0, .data_pa = DATA0, .window = {DATA_FIRST, DATA_BLOCKS, BLOCK, 0}};
  port.record = (struct ufs_slot){.page = page1, .page_pa = PAGE1, .data_pa = DATA1, .window = {RECORD_FIRST, RECORD_BLOCKS, BLOCK, 0}};
  CHECK(ufs_port_open(&port) && ufs_record_open(&port));
  ufs_port_end(&port);
}

static enum ufs_status write_blocks(uint32_t lba, uint32_t blocks, uint8_t value) {
  struct ufs_command c;
  struct ufs_result r = {0};
  if (!ufs_port_begin(&port)) return UFS_HOST_ERROR; // 取不到就一个字节也不碰
  memset(data0, value, blocks * BLOCK);
  CHECK(ufs_cmd_write(&c, lba, blocks, BLOCK, DISK));
  enum ufs_status status = ufs_port_send(&port, &c, 0, TIMEOUT, &r);
  ufs_port_end(&port);
  return status;
}
static void (*paused)(void);     // 取得 1 号槽以后、发出命令之前停在这里
static enum ufs_status write_record_as(uint8_t value, bool last) {
  struct ufs_command c;
  struct ufs_result r = {0};
  if (!ufs_record_begin(&port, last)) return UFS_HOST_ERROR;
  memset(data1, value, sizeof data1);
  if (paused) { void (*run)(void) = paused; paused = 0; run(); }
  CHECK(ufs_cmd_write(&c, RECORD_FIRST, RECORD_BLOCKS, BLOCK, DISK));
  enum ufs_status status = ufs_record_send(&port, &c, 0, TIMEOUT, &r);
  if (status == UFS_OK) { ufs_cmd_synchronize_cache(&c); status = ufs_record_send(&port, &c, 0, TIMEOUT, &r); }
  ufs_record_end(&port);
  return status;
}
static enum ufs_status write_record(uint8_t value) { return write_record_as(value, false); }

static void test_normal(void) {
  struct ufs_command c;
  struct ufs_result r;
  fresh();
  CHECK(write_blocks(200, 3, 0x51) == UFS_OK && disk[200][0] == 0x51 && disk[202][4095] == 0x51 && !disk[203][0]);
  CHECK(ufs_port_begin(&port) && !ufs_port_begin(&port));
  CHECK(ufs_port_nop(&port, TIMEOUT, &r) == UFS_OK);
  memset(data0, 0, sizeof data0);
  ufs_cmd_read(&c, 200, 3, BLOCK, DISK);
  CHECK(ufs_port_send(&port, &c, 0, TIMEOUT, &r) == UFS_OK && data0[0] == 0x51 && r.transferred == 3 * BLOCK);
  ufs_port_end(&port);
  CHECK(port.count.commands == 3 && port.count.slowest_us >= 150 && port.count.slowest_us < 400);
  // 没有取得就不能发
  CHECK(ufs_port_send(&port, &c, 0, TIMEOUT, &r) == UFS_HOST_ERROR && m.rings[0] == 3);
  CHECK(!m.violations);
}

// 一条写入没有等到结果：之后的写入、重试和同步都不能改动原来的命令和数据
static void test_timeout_keeps_memory(void) {
  static uint8_t page[4096], data[UFS_MAX_TRANSFER];
  struct ufs_command c;
  struct ufs_result r;
  fresh();
  m.stuck[0] = true;
  CHECK(ufs_port_accept(&port));
  CHECK(write_blocks(300, 2, 0x51) == UFS_PENDING);
  ufs_port_finish(&port);
  CHECK(ufs_port_lost(&port) && !ufs_port_usable(&port) && m.clock >= TIMEOUT && m.clock < TIMEOUT + 1000);
  CHECK(port.fault.doorbell == 1 && !(m.regs[UFS_REG_UTRLRSR / 4] & 1));
  memcpy(page, page0, 4096); memcpy(data, data0, sizeof data);
  CHECK(!ufs_port_accept(&port) && ufs_port_drained(&port));
  CHECK(write_blocks(400, 1, 0x67) == UFS_HOST_ERROR);
  ufs_cmd_synchronize_cache(&c);
  CHECK(ufs_port_send(&port, &c, 0, TIMEOUT, &r) == UFS_HOST_ERROR && ufs_port_nop(&port, TIMEOUT, &r) == UFS_HOST_ERROR);
  CHECK(write_record(0x77) == UFS_HOST_ERROR);
  ufs_port_end(&port); ufs_port_close(&port);
  CHECK(ufs_port_lost(&port) && !memcmp(page, page0, 4096) && !memcmp(data, data0, sizeof data) && m.rings[0] == 1 && !m.rings[1]);
  // 迟到的完成：内容仍然是当初那一条
  m.stuck[0] = false; m.regs[UFS_REG_UTRLRSR / 4] = 1; run_device();
  CHECK(!m.violations && disk[300][0] == 0x51 && !disk[400][0]);
}

// 门铃清了，完成状态仍是发出时的初值：说不清内存归谁，和没有等到结果一样处理
static void test_no_result(void) {
  fresh();
  m.no_result[0] = true;
  CHECK(write_blocks(300, 2, 0x51) == UFS_PENDING && ufs_port_lost(&port) && !(m.regs[UFS_REG_UTRLRSR / 4] & 1) && !port.fault.doorbell);
  m.no_result[0] = false;
  CHECK(write_blocks(400, 1, 0x67) == UFS_HOST_ERROR && data0[0] == 0x51 && m.rings[0] == 1 && !disk[400][0]);
  fresh();                                        // 记录用的槽出这种事，不影响平时的读写
  m.no_result[1] = true;
  CHECK(write_record(0x7a) == UFS_PENDING && write_record(0x7b) == UFS_HOST_ERROR && data1[0] == 0x7a);
  CHECK(ufs_port_usable(&port) && write_blocks(210, 1, 9) == UFS_OK && disk[210][0] == 9 && !m.violations);
}

static void raise_fatal(void) { m.regs[UFS_REG_IS / 4] = 1u << 16; }
static void test_answers(void) {
  fresh();
  m.answer_attention = 3; CHECK(write_blocks(200, 1, 1) == UFS_OK && m.rings[0] == 4);
  m.answer_abort = 1; CHECK(write_blocks(200, 1, 2) == UFS_OK && disk[200][0] == 2);
  m.answer_abort = 9; CHECK(write_blocks(200, 1, 3) == UFS_CHECK_CONDITION && m.answer_abort == 5 && ufs_port_usable(&port));
  m.answer_abort = 0;
  // 设备忙很久，然后恢复。以前重试四次、约 40 毫秒就放弃
  m.answer_busy = 100; CHECK(write_blocks(200, 1, 4) == UFS_OK && disk[200][0] == 4);
  // 一直忙：报错，但设备每次都有答复，内存没有丢
  uint64_t start = m.clock;
  m.never_ready = 1; CHECK(write_blocks(200, 1, 5) == UFS_BUSY_RETRY && m.clock - start >= TIMEOUT && m.clock - start < TIMEOUT + 20000);
  m.never_ready = 0; CHECK(ufs_port_usable(&port) && write_blocks(200, 1, 6) == UFS_OK && !m.violations);
  // 致命错误
  m.stuck[0] = true; m.regs[UFS_REG_IS / 4] = 0; start = m.clock;
  CHECK(ufs_port_begin(&port));
  struct ufs_command c; struct ufs_result r;
  ufs_cmd_test_unit_ready(&c);
  m.regs[UFS_REG_IS / 4] = 0;
  m.hook = raise_fatal;
  CHECK(ufs_port_send(&port, &c, 0, TIMEOUT, &r) == UFS_PENDING && m.clock - start < 1000 && ufs_port_lost(&port) && port.fault.interrupts == 1u << 16);
}
// 最后的记录和平时的读写同时进行
static enum ufs_status inner;
static void record_meanwhile(void) { inner = write_record(0x77); }
static void write_meanwhile(void) { inner = write_blocks(500, 64, 0x33); }
static void test_record(void) {
  fresh();
  m.delay = 5000;
  m.hook = record_meanwhile;
  CHECK(write_blocks(200, 64, 0x51) == UFS_OK && inner == UFS_OK);
  CHECK(disk[200][0] == 0x51 && disk[263][0] == 0x51 && disk[RECORD_FIRST][0] == 0x77 && disk[RECORD_FIRST + 63][4095] == 0x77 && m.flushes == 1);
  m.hook = write_meanwhile; // 填写 0 号槽时不能清掉列表里 1 号槽的描述符
  CHECK(write_record(0x78) == UFS_OK && inner == UFS_OK && disk[500][0] == 0x33 && disk[RECORD_FIRST][0] == 0x78);
  CHECK(!m.violations);
  // 平时的一条停在半路（panic 时另一个核心的情形），记录仍然写得进去，那一条的内存不受影响
  CHECK(ufs_port_begin(&port));
  memset(data0, 0x51, sizeof data0);
  CHECK(write_record(0x79) == UFS_OK && disk[RECORD_FIRST][0] == 0x79 && data0[0] == 0x51);
  ufs_port_end(&port);
  // 两个槽各自的可写范围
  struct ufs_command c; struct ufs_result r;
  CHECK(ufs_record_begin(&port, false) && !ufs_record_begin(&port, false));
  ufs_cmd_write(&c, 200, 1, BLOCK, DISK); CHECK(ufs_record_send(&port, &c, 0, TIMEOUT, &r) == UFS_HOST_ERROR);
  ufs_cmd_write(&c, RECORD_FIRST + 63, 2, BLOCK, DISK); CHECK(ufs_record_send(&port, &c, 0, TIMEOUT, &r) == UFS_HOST_ERROR);
  ufs_record_end(&port);
  CHECK(write_blocks(RECORD_FIRST, 1, 1) == UFS_HOST_ERROR && write_blocks(DATA_FIRST + DATA_BLOCKS, 1, 1) == UFS_HOST_ERROR);
  // 记录自己没有等到结果：只停用记录，平时的读写照常
  m.stuck[1] = true;
  CHECK(write_record(0x7a) == UFS_PENDING && ufs_port_usable(&port) && write_blocks(210, 1, 9) == UFS_OK && disk[210][0] == 9);
  CHECK(write_record(0x7b) == UFS_HOST_ERROR && data1[0] == 0x7a && !m.violations);
  // 控制器只有一个槽时不启用
  fresh(); port.record.state = UFS_PORT_OFF; m.regs[UFS_REG_CAP / 4] = 0;
  CHECK(!ufs_record_open(&port) && !ufs_record_begin(&port, false));
}

// 清空旧记录的一方可能停在任何一处，这时最后的记录来了。无论怎样，留在盘上的都是最后的记录
static void last_meanwhile(void) { inner = write_record_as(0x99, true); }
static void test_last_record(void) {
  fresh();                                        // 还没有取得槽：之后不能再开始
  CHECK(write_record_as(0x99, true) == UFS_OK && write_record(0) == UFS_HOST_ERROR && disk[RECORD_FIRST][0] == 0x99);
  CHECK(write_record_as(0x9a, true) == UFS_OK && disk[RECORD_FIRST][0] == 0x9a);
  fresh();                                        // 取得了槽，还没有发出：最后的记录要等，但旧的也不能再发出
  paused = last_meanwhile;
  CHECK(write_record(0) == UFS_NOT_SENT && inner == UFS_HOST_ERROR && !m.rings[1]);
  CHECK(write_record_as(0x99, true) == UFS_OK && disk[RECORD_FIRST][0] == 0x99 && write_record(0) == UFS_HOST_ERROR);
  fresh();                                        // 已经发出：等它做完，最后的记录写在它后面
  m.delay = 5000;
  m.hook = last_meanwhile;
  CHECK(write_record(1) == UFS_NOT_SENT && inner == UFS_HOST_ERROR && disk[RECORD_FIRST][0] == 1 && m.rings[1] == 1);
  CHECK(write_record_as(0x99, true) == UFS_OK && disk[RECORD_FIRST][0] == 0x99 && !m.violations);
}

static void test_closing(void) {
  fresh();
  CHECK(ufs_port_accept(&port));
  ufs_port_stop_accepting(&port, m.clock + 500000);
  CHECK(!ufs_port_accept(&port) && !ufs_port_drained(&port));
  CHECK(write_blocks(200, 1, 7) == UFS_OK);       // 已经接受的仍然做完
  ufs_port_finish(&port);
  CHECK(ufs_port_drained(&port) && ufs_port_begin(&port));
  ufs_port_close(&port); ufs_port_end(&port);
  CHECK(!ufs_port_usable(&port) && !ufs_port_lost(&port) && write_blocks(201, 1, 7) == UFS_HOST_ERROR && !disk[201][0]);
  CHECK(write_record(0x70) == UFS_OK && disk[RECORD_FIRST][0] == 0x70); // 收尾之后还能写最后的记录
  // 正在等待的请求不能拖过收尾的期限
  fresh();
  m.stuck[0] = true;
  ufs_port_accept(&port);
  uint64_t start = m.clock;
  ufs_port_stop_accepting(&port, start + 300000);
  CHECK(write_blocks(200, 1, 7) == UFS_PENDING && m.clock - start >= 1000000 && m.clock - start < 1001000 && ufs_port_lost(&port));
  // 期限到了的时候设备只是慢，等它做完
  fresh();
  m.delay = 900000;
  ufs_port_stop_accepting(&port, m.clock + 1000);
  CHECK(write_blocks(200, 1, 7) == UFS_OK && ufs_port_usable(&port));
  // 一个请求分成很多段：期限到了以后，剩下的段不再发出，内存仍然可用
  fresh();
  m.delay = 900000;
  start = m.clock;
  ufs_port_stop_accepting(&port, start + 6000000);
  unsigned sent = 0;
  while (sent < 14 && write_blocks(200 + 64 * sent, 64, 7) == UFS_OK) sent++;
  CHECK(sent == 7 && m.clock - start < 7000000 && ufs_port_usable(&port) && m.rings[0] == 7 && write_blocks(200, 1, 8) == UFS_NOT_SENT);
  // 设备忙，等着重发时期限到了：不再发出，盘上的内容不变
  fresh();
  m.answer_busy = 1;
  ufs_port_stop_accepting(&port, m.clock + 5000);
  CHECK(write_blocks(200, 1, 7) == UFS_BUSY_RETRY && m.rings[0] == 1 && !disk[200][0] && ufs_port_usable(&port));
  fresh();
  m.answer_busy = 3;                              // 期限还早时照常重发
  ufs_port_stop_accepting(&port, m.clock + 500000);
  CHECK(write_blocks(200, 1, 7) == UFS_OK && m.rings[0] == 4 && disk[200][0] == 7);
}

// 几个线程一起读写，另一个线程中途收尾
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static bool over;
static uint32_t done, refused, late, wrong;
static bool closed;
static void *device_thread(void *unused) {
  while (!__atomic_load_n(&over, __ATOMIC_SEQ_CST)) {
    pthread_mutex_lock(&modelLock);
    __atomic_add_fetch(&m.clock, 20, __ATOMIC_SEQ_CST);
    run_device();
    pthread_mutex_unlock(&modelLock);
    sched_yield();
  }
  return unused;
}
static void *worker(void *number) {
  const uint32_t me = (uint32_t)(size_t)number, lba = DATA_FIRST + me * 8;
  unsigned seed = me;
  for (;;) {
    if (!ufs_port_accept(&port)) { __atomic_add_fetch(&refused, 1, __ATOMIC_SEQ_CST); return 0; }
    if (__atomic_load_n(&closed, __ATOMIC_SEQ_CST)) __atomic_add_fetch(&late, 1, __ATOMIC_SEQ_CST);
    uint8_t value = (uint8_t)rand_r(&seed);
    struct ufs_command c; struct ufs_result r;
    pthread_mutex_lock(&gate);
    if (!ufs_port_begin(&port)) abort();
    memset(data0, value, 8 * BLOCK);
    ufs_cmd_write(&c, lba, 8, BLOCK, DISK);
    bool good = ufs_port_send(&port, &c, 0, UINT32_MAX, &r) == UFS_OK;
    memset(data0, 0xee, 8 * BLOCK);
    ufs_cmd_read(&c, lba, 8, BLOCK, DISK);
    good = good && ufs_port_send(&port, &c, 0, UINT32_MAX, &r) == UFS_OK && data0[0] == value && data0[8 * BLOCK - 1] == value;
    ufs_port_end(&port);
    pthread_mutex_unlock(&gate);
    if (!good) __atomic_add_fetch(&wrong, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&done, 1, __ATOMIC_SEQ_CST);
    ufs_port_finish(&port);
  }
}
static void test_threads(void) {
  fresh();
  threaded = true;
  m.delay = 60;
  pthread_t device, workers[6];
  pthread_create(&device, 0, device_thread, 0);
  for (size_t i = 0; i < 6; i++) pthread_create(&workers[i], 0, worker, (void *)i);
  while (__atomic_load_n(&done, __ATOMIC_SEQ_CST) < 3000) sched_yield();
  CHECK(write_record(0x42) == UFS_OK);
  ufs_port_stop_accepting(&port, UINT64_MAX);
  while (!ufs_port_drained(&port)) sched_yield();
  __atomic_store_n(&closed, true, __ATOMIC_SEQ_CST);
  const uint32_t rings = m.rings[0];
  CHECK(ufs_port_begin(&port));
  ufs_port_close(&port);
  for (int i = 0; i < 6; i++) pthread_join(workers[i], 0);
  CHECK(write_record(0x43) == UFS_OK);
  __atomic_store_n(&over, true, __ATOMIC_SEQ_CST);
  pthread_join(device, 0);
  CHECK(refused == 6 && !late && !wrong && m.rings[0] == rings && rings == 2 * done && !m.violations && !port.accepted && disk[RECORD_FIRST][0] == 0x43);
  threaded = false;
}

static void test_gpt_exclusive(void) {
  static uint8_t table[128 * 128];
  struct ufs_gpt g = {.first_usable = 6, .last_usable = 9999, .entry_count = 128, .entry_size = 128};
  struct { uint64_t first, last; } parts[] = {{6, 99}, {100, 999}, {1000, 4999}};
  for (int i = 0; i < 3; i++) { uint8_t *e = table + 128 * i; e[0] = 1; memcpy(e + 32, &parts[i].first, 8); memcpy(e + 40, &parts[i].last, 8); }
  CHECK(ufs_gpt_exclusive(&g, table, 1, 100, 900) && ufs_gpt_exclusive(&g, table, 1, 900, 100));
  CHECK(!ufs_gpt_exclusive(&g, table, 1, 100, 901) && !ufs_gpt_exclusive(&g, table, 1, 99, 2) && !ufs_gpt_exclusive(&g, table, 1, 100, 0) && !ufs_gpt_exclusive(&g, table, 5, 100, 1));
  CHECK(!ufs_gpt_exclusive(&g, table, 1, 500, UINT64_MAX));
  // 第四项与第二项起点相同。按起点排除自己的办法会漏掉它
  uint8_t *e = table + 128 * 3; uint64_t first = 100, last = 100;
  e[0] = 1; memcpy(e + 32, &first, 8); memcpy(e + 40, &last, 8);
  CHECK(!ufs_gpt_exclusive(&g, table, 1, 100, 900) && ufs_gpt_exclusive(&g, table, 1, 101, 899));
  first = 990; last = 20000; memcpy(e + 32, &first, 8); memcpy(e + 40, &last, 8); // 自己越界，但压住了末尾
  CHECK(!ufs_gpt_exclusive(&g, table, 1, 100, 900) && ufs_gpt_exclusive(&g, table, 1, 100, 890) && !ufs_gpt_exclusive(&g, table, 2, 1000, 4000));
  first = 50; last = 40; memcpy(e + 32, &first, 8); memcpy(e + 40, &last, 8);     // 头尾颠倒，说明分区表有问题
  CHECK(!ufs_gpt_exclusive(&g, table, 1, 100, 900));
}

int main(void) {
  test_normal(); test_timeout_keeps_memory(); test_no_result(); test_answers(); test_record(); test_last_record(); test_closing(); test_gpt_exclusive(); test_threads();
  printf("%s：%d 项检查，%d 项失败\n", failures ? "FAIL" : "PASS", checks, failures);
  return failures != 0;
}
