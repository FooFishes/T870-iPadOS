// 见 UfsPort.h
#include "UfsPort.h"

enum { DESCRIPTOR_SIZE = 32, ATTEMPTS = 4, ABORTED_COMMAND = 0x0b, SHORTEST = 1000000 };

static uint32_t get(const uint32_t *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static void set(uint32_t *p, uint32_t v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }
static bool change(uint32_t *p, uint32_t from, uint32_t to) {
  return __atomic_compare_exchange_n(p, &from, to, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
static uint32_t reg(struct ufs_port *p, uint32_t offset) { return p->ops->read(p->context, offset); }

bool ufs_port_open(struct ufs_port *p) {
  volatile uint8_t *page = p->normal.page;
  for (unsigned i = 0; i < UFS_PAGE_SIZE; i++) page[i] = 0;
  p->normal.index = 0;
  p->ops->write(p->context, UFS_REG_IE, 0); // 用轮询，不使用中断
  p->ops->write(p->context, UFS_REG_UTRLRSR, 0);
  p->ops->write(p->context, UFS_REG_UTRLBA, (uint32_t)p->normal.page_pa);
  p->ops->write(p->context, UFS_REG_UTRLBAU, (uint32_t)(p->normal.page_pa >> 32));
  p->ops->write(p->context, UFS_REG_UTRLRSR, 1);
  uint64_t actual = reg(p, UFS_REG_UTRLBA) | (uint64_t)reg(p, UFS_REG_UTRLBAU) << 32;
  if (actual != p->normal.page_pa || !(reg(p, UFS_REG_UTRLRSR) & 1)) return false;
  set(&p->normal.state, UFS_PORT_HELD);
  return true;
}

// 先登记再看有没有在收尾：收尾的一方先置 closing 再看登记数，两边总有一边看得到对方
bool ufs_port_accept(struct ufs_port *p) {
  __atomic_add_fetch(&p->accepted, 1, __ATOMIC_SEQ_CST);
  if (!get(&p->closing) && ufs_port_usable(p)) return true;
  ufs_port_finish(p);
  return false;
}
void ufs_port_finish(struct ufs_port *p) { __atomic_sub_fetch(&p->accepted, 1, __ATOMIC_SEQ_CST); }

bool ufs_port_begin(struct ufs_port *p) { return change(&p->normal.state, UFS_PORT_IDLE, UFS_PORT_HELD); }
void ufs_port_end(struct ufs_port *p) { change(&p->normal.state, UFS_PORT_HELD, UFS_PORT_IDLE); }
void ufs_port_close(struct ufs_port *p) { change(&p->normal.state, UFS_PORT_HELD, UFS_PORT_CLOSED); }
bool ufs_port_usable(const struct ufs_port *p) {
  uint32_t state = get(&p->normal.state);
  return state == UFS_PORT_IDLE || state == UFS_PORT_HELD;
}
bool ufs_port_lost(const struct ufs_port *p) { return get(&p->normal.state) == UFS_PORT_LOST; }

void ufs_port_stop_accepting(struct ufs_port *p, uint64_t deadline) {
  __atomic_store_n(&p->deadline, deadline, __ATOMIC_SEQ_CST);
  set(&p->closing, 1);
}
bool ufs_port_closing(const struct ufs_port *p) { return get(&p->closing); }
bool ufs_port_drained(const struct ufs_port *p) { return !get(&p->accepted); }

static bool past_deadline(struct ufs_port *p, const struct ufs_slot *slot, uint64_t now) {
  uint64_t deadline = slot->index ? 0 : __atomic_load_n(&p->deadline, __ATOMIC_SEQ_CST);
  return deadline && now >= deadline;
}

// 0 号槽的描述符就在命令页开头；1 号槽的放在同一个列表的下一格，其余部分仍在自己的页里
static volatile uint8_t *descriptor(struct ufs_port *p, const struct ufs_slot *slot) {
  return p->normal.page + DESCRIPTOR_SIZE * slot->index;
}

// 没有等到结果：这个槽的内存从此作废
static enum ufs_status lose(struct ufs_port *p, struct ufs_slot *slot, uint32_t interrupts) {
  set(&slot->state, UFS_PORT_LOST);
  if (slot->index) return UFS_PENDING; // 平时的读写不受影响，由它们自己发现控制器停了
  p->fault.doorbell = reg(p, UFS_REG_UTRLDBR);
  p->fault.interrupts = interrupts;
  p->fault.status = reg(p, UFS_REG_HCS);
  for (unsigned i = 0; i < 5; i++) p->fault.errors[i] = reg(p, UFS_REG_UECPA + 4 * i);
  p->ops->write(p->context, UFS_REG_UTRLRSR, 0);
  return UFS_PENDING;
}

// 命令页已经填好，交给控制器并等到结果
static enum ufs_status ring(struct ufs_port *p, struct ufs_slot *slot, uint32_t timeout_us, struct ufs_result *r) {
  const uint32_t bit = 1u << slot->index;
  slot->page[UFS_REQUEST_OFFSET + 3] = slot->index; // 设备用标签区分同时进行的命令
  if (!ufs_guard(slot->page, slot->page_pa, &slot->window)) return UFS_HOST_ERROR;
  if (slot->index) {
    volatile uint8_t *entry = descriptor(p, slot);
    for (unsigned i = 0; i < DESCRIPTOR_SIZE; i++) entry[i] = slot->page[i];
    for (unsigned i = 0; i < DESCRIPTOR_SIZE; i++) if (entry[i] != slot->page[i]) return UFS_HOST_ERROR;
  } else {
    p->ops->write(p->context, UFS_REG_IS, reg(p, UFS_REG_IS));
  }
  const uint64_t start = p->ops->now(p->context);
  p->ops->write(p->context, UFS_REG_UTRLDBR, bit);
  uint64_t now = start;
  bool answered = true;
  while (reg(p, UFS_REG_UTRLDBR) & bit) {
    now = p->ops->now(p->context);
    // 期限刚好落在新发出的命令上时，也给它 1 秒：放弃一条命令就再也不能使用闪存
    if ((reg(p, UFS_REG_IS) & UFS_IS_FATAL) || now - start >= timeout_us || (now - start >= SHORTEST && past_deadline(p, slot, now))) {
      answered = !(reg(p, UFS_REG_UTRLDBR) & bit); // 可能恰好在这时完成
      break;
    }
    // 小的读取约 100 微秒，直接等；更久的让出处理器
    p->ops->wait(p->context, now - start < 200 ? 2 : 100);
  }
  const uint32_t interrupts = reg(p, UFS_REG_IS);
  if (!answered || (!slot->index && (interrupts & UFS_IS_FATAL))) return lose(p, slot, interrupts);
  if (slot->index) {
    volatile uint8_t *entry = descriptor(p, slot);
    for (unsigned i = 0; i < DESCRIPTOR_SIZE; i++) slot->page[i] = entry[i];
  }
  const enum ufs_status status = ufs_decode(slot->page, r);
  // 门铃已经清了，完成状态却还是发出时填的初值：说不清控制器有没有放开这块内存，按没有等到结果处理
  if (status == UFS_PENDING) return lose(p, slot, interrupts);
  if (!slot->index) {
    const uint64_t took = p->ops->now(p->context) - start;
    p->count.commands++;
    p->count.busy_us += took;
    if (took > p->count.slowest_us) p->count.slowest_us = took > UINT32_MAX ? UINT32_MAX : (uint32_t)took;
  }
  return status;
}

static enum ufs_status send(struct ufs_port *p, struct ufs_slot *slot, const struct ufs_command *c, uint8_t lun, uint64_t data_pa,
                            uint32_t timeout_us, struct ufs_result *r) {
  const uint64_t start = p->ops->now(p->context), limit = start + timeout_us; // 到这时就不再重发。每一次发出仍有完整的等待时间
  // 一个请求分成很多段时，期限到了以后剩下的段不再发出，否则收尾要等它们全部做完
  if (past_deadline(p, slot, start)) return UFS_NOT_SENT;
  for (unsigned attempt = 1;;) {
    // 每次都重新确认：上一次可能已经把这个槽弄丢了
    if (get(&slot->state) != UFS_PORT_HELD) return UFS_HOST_ERROR;
    if (!(c ? ufs_prepare(slot->page, slot->page_pa, c, lun, data_pa, &slot->window) : ufs_prepare_nop(slot->page, slot->page_pa)))
      return UFS_HOST_ERROR;
    enum ufs_status status = ring(p, slot, timeout_us, r);
    const bool busy = status == UFS_BUSY_RETRY;
    if (!busy && status != UFS_UNIT_ATTENTION && !(status == UFS_CHECK_CONDITION && r->sense_key == ABORTED_COMMAND)) return status;
    if (!busy && ++attempt > ATTEMPTS) return status;
    if (busy) p->ops->wait(p->context, 10000);
    // 等过之后才看时间，否则这 10 毫秒里期限到了，仍会再发一次
    const uint64_t now = p->ops->now(p->context);
    if (now >= limit || past_deadline(p, slot, now)) return status; // 有明确的答复，只是没有做，内存仍然可用
    if (!slot->index) p->count.retries++;
  }
}

enum ufs_status ufs_port_send(struct ufs_port *p, const struct ufs_command *c, uint8_t lun, uint32_t timeout_us, struct ufs_result *r) {
  return send(p, &p->normal, c, lun, p->normal.data_pa, timeout_us, r);
}
enum ufs_status ufs_port_nop(struct ufs_port *p, uint32_t timeout_us, struct ufs_result *r) {
  return send(p, &p->normal, 0, 0, 0, timeout_us, r);
}

// ---- 1 号槽 ----

bool ufs_record_open(struct ufs_port *p) {
  if (!p->record.page || p->record.page == p->normal.page || !(reg(p, UFS_REG_CAP) & 0x1f)) return false; // CAP 的低 5 位是槽数减一
  p->record.index = 1;
  return change(&p->record.state, UFS_PORT_OFF, UFS_PORT_IDLE);
}
bool ufs_record_begin(struct ufs_port *p, bool last) {
  // 先封住再取槽，另一方先取槽再看有没有封住：总有一边看得到对方
  if (last) set(&p->sealed, 1);
  if (ufs_port_lost(p) || !change(&p->record.state, UFS_PORT_IDLE, UFS_PORT_HELD)) return false;
  p->last = last;
  if ((last || !get(&p->sealed)) && (reg(p, UFS_REG_UTRLRSR) & 1) && !(reg(p, UFS_REG_UTRLDBR) & 1u << p->record.index)) return true;
  ufs_record_end(p);
  return false;
}
void ufs_record_end(struct ufs_port *p) { change(&p->record.state, UFS_PORT_HELD, UFS_PORT_IDLE); }
enum ufs_status ufs_record_send(struct ufs_port *p, const struct ufs_command *c, uint64_t offset, uint32_t timeout_us, struct ufs_result *r) {
  if (!p->last && get(&p->sealed)) return UFS_NOT_SENT; // 取得槽以后停了很久，最后的记录已经在等
  return send(p, &p->record, c, p->record.window.lun, p->record.data_pa + offset, timeout_us, r);
}
