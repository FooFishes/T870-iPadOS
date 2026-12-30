// 见 UfsCore.h
#include "UfsCore.h"

static void put_le32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put_be32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i)); }
static void put_be64(uint8_t *p, uint64_t v) { put_be32(p, (uint32_t)(v >> 32)); put_be32(p + 4, (uint32_t)v); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t be32(const uint8_t *p) { return be16(p) << 16 | be16(p + 2); }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
// 命令页是非缓存映射，逐字节访问，不让编译器换成要求对齐或使用 dc zva 的库函数
static void fill(volatile uint8_t *p, uint8_t v, size_t n) { while (n--) *p++ = v; }

// ---- 接管检查 ----

#define GDSC_POWER_ON (1u << 31)
#define BRANCH_ENABLE (1u << 0)

enum ufs_verdict ufs_check_clocks(const struct ufs_snapshot *s) {
  if (!s->has_gcc) return UFS_ADOPT_OK;
  if (!(s->gdsc & GDSC_POWER_ON)) return UFS_ADOPT_POWER_OFF;
  // 硬件门控的时钟空闲时会报告关闭（bit 31），所以只看使能位
  if (!(s->ahb & BRANCH_ENABLE) || !(s->axi & BRANCH_ENABLE)) return UFS_ADOPT_CLOCK_OFF;
  return UFS_ADOPT_OK;
}

enum ufs_verdict ufs_check_host(const struct ufs_snapshot *s) {
  enum ufs_verdict clocks = ufs_check_clocks(s);
  if (clocks != UFS_ADOPT_OK) return clocks;
  if (s->cap == UINT32_MAX || s->hcs == UINT32_MAX || !s->version) return UFS_ADOPT_DEAD_BUS;
  if (!(s->hce & 1)) return UFS_ADOPT_DISABLED;
  if (!(s->hcs & UFS_HCS_DEVICE_PRESENT)) return UFS_ADOPT_NO_LINK;
  if (!(s->hcs & UFS_HCS_LIST_READY)) return UFS_ADOPT_NOT_READY;
  if (s->doorbell || s->task_doorbell) return UFS_ADOPT_BUSY;
  return UFS_ADOPT_OK;
}

const char *ufs_verdict_name(enum ufs_verdict v) {
  switch (v) {
    case UFS_ADOPT_OK: return "ok";
    case UFS_ADOPT_POWER_OFF: return "power domain off";
    case UFS_ADOPT_CLOCK_OFF: return "clock off";
    case UFS_ADOPT_DEAD_BUS: return "registers unreadable";
    case UFS_ADOPT_DISABLED: return "controller disabled (HCE=0)";
    case UFS_ADOPT_NO_LINK: return "no device on the link (HCS.DP=0)";
    case UFS_ADOPT_NOT_READY: return "request list not ready";
    case UFS_ADOPT_BUSY: return "firmware requests outstanding";
  }
  return "?";
}

enum ufs_stream ufs_smmu_stream(uint32_t scr0, const uint32_t *smr, const uint32_t *s2cr, unsigned count,
                                uint16_t sid, int *matched) {
  *matched = -1;
  if (scr0 & 1) return UFS_STREAM_BYPASS; // CLIENTPD：整个 SMMU 不参与
  for (unsigned i = 0; i < count; i++) {
    uint32_t mask = smr[i] >> 16 & 0x7fff;
    if (!(smr[i] >> 31) || ((smr[i] ^ sid) & 0x7fff & ~mask)) continue;
    *matched = (int)i;
    switch (s2cr[i] >> 16 & 3) {
      case 0: return UFS_STREAM_TRANSLATED;
      case 1: return UFS_STREAM_BYPASS;
      default: return UFS_STREAM_FAULT;
    }
  }
  return scr0 & (1u << 10) ? UFS_STREAM_FAULT : UFS_STREAM_BYPASS; // USFCFG：没有匹配项时
}

uint32_t ufs_smmu_bank_offset(uint32_t id1, unsigned bank) {
  return ((1u << ((id1 >> 28 & 7) + 1)) + bank) << (id1 >> 31 ? 16 : 12);
}

bool ufs_smmu_bank_exclusive(const uint32_t *smr, const uint32_t *s2cr, unsigned count, unsigned bank) {
  unsigned users = 0;
  for (unsigned i = 0; i < count; i++) users += smr[i] >> 31 && !(s2cr[i] >> 16 & 3) && (s2cr[i] & 0xff) == bank;
  return users == 1;
}

const char *ufs_stream_name(enum ufs_stream s) {
  return s == UFS_STREAM_BYPASS ? "bypass" : s == UFS_STREAM_TRANSLATED ? "translated" : "fault";
}

// ---- 请求 ----

enum { UPIU_NOP_OUT = 0x00, UPIU_COMMAND = 0x01, UPIU_NOP_IN = 0x20, UPIU_RESPONSE = 0x21 };
enum { UPIU_FLAG_READ = 0x40, UPIU_FLAG_WRITE = 0x20 };
enum { OCS_SUCCESS = 0, OCS_INVALID = 0x0f };
enum { DIRECTION_NONE = 0, DIRECTION_TO_DEVICE = 1, DIRECTION_FROM_DEVICE = 2 };

static void command_clear(struct ufs_command *c, uint8_t opcode, uint32_t length) {
  fill((uint8_t *)c, 0, sizeof *c);
  c->cdb[0] = opcode;
  c->length = length;
}

void ufs_cmd_test_unit_ready(struct ufs_command *c) { command_clear(c, UFS_OP_TEST_UNIT_READY, 0); }

void ufs_cmd_inquiry(struct ufs_command *c, uint8_t length) {
  command_clear(c, UFS_OP_INQUIRY, length);
  c->cdb[4] = length;
}

void ufs_cmd_read_capacity(struct ufs_command *c) {
  command_clear(c, UFS_OP_READ_CAPACITY_16, 32);
  c->cdb[1] = 0x10;
  put_be32(c->cdb + 10, 32);
}

void ufs_cmd_report_luns(struct ufs_command *c, uint32_t length) {
  command_clear(c, UFS_OP_REPORT_LUNS, length);
  put_be32(c->cdb + 6, length);
}

static bool transfer(struct ufs_command *c, uint8_t short_op, uint8_t long_op, uint64_t lba, uint32_t blocks,
                     uint32_t block_size, uint64_t lu_blocks) {
  if (!blocks || !block_size || block_size > UFS_MAX_BLOCK_SIZE || blocks > UFS_MAX_TRANSFER / block_size ||
      lba >= lu_blocks || blocks > lu_blocks - lba) return false;
  if (lba + blocks - 1 <= UINT32_MAX) {
    command_clear(c, short_op, blocks * block_size);
    put_be32(c->cdb + 2, (uint32_t)lba);
    c->cdb[7] = (uint8_t)(blocks >> 8);
    c->cdb[8] = (uint8_t)blocks;
  } else {
    command_clear(c, long_op, blocks * block_size);
    put_be64(c->cdb + 2, lba);
    put_be32(c->cdb + 10, blocks);
  }
  return true;
}

bool ufs_cmd_read(struct ufs_command *c, uint64_t lba, uint32_t blocks, uint32_t block_size, uint64_t lu_blocks) {
  return transfer(c, UFS_OP_READ_10, UFS_OP_READ_16, lba, blocks, block_size, lu_blocks);
}

bool ufs_cmd_write(struct ufs_command *c, uint64_t lba, uint32_t blocks, uint32_t block_size, uint64_t lu_blocks) {
  return transfer(c, UFS_OP_WRITE_10, UFS_OP_WRITE_16, lba, blocks, block_size, lu_blocks);
}

void ufs_cmd_synchronize_cache(struct ufs_command *c) { command_clear(c, UFS_OP_SYNCHRONIZE_CACHE_10, 0); }

static bool is_write(const uint8_t *cdb) { return cdb[0] == UFS_OP_WRITE_10 || cdb[0] == UFS_OP_WRITE_16; }

// 按命令本身的字节重新算出写入范围，不相信调用者
static bool write_allowed(const uint8_t *cdb, uint32_t length, uint8_t lun, const struct ufs_window *w) {
  if (!w || !w->blocks || !w->block_size || lun != w->lun || w->first + w->blocks < w->first) return false;
  bool small = cdb[0] == UFS_OP_WRITE_10;
  uint64_t lba = small ? be32(cdb + 2) : be64(cdb + 2);
  uint32_t blocks = small ? (uint32_t)be16(cdb + 7) : be32(cdb + 10);
  if (!blocks || cdb[1] || (uint64_t)blocks * w->block_size != length) return false;
  return lba >= w->first && lba - w->first < w->blocks && blocks <= w->blocks - (lba - w->first);
}

static bool opcode_allowed(const uint8_t *cdb) {
  switch (cdb[0]) {
    case UFS_OP_TEST_UNIT_READY:
    case UFS_OP_INQUIRY:
    case UFS_OP_READ_10:
    case UFS_OP_READ_16:
    case UFS_OP_WRITE_10:
    case UFS_OP_WRITE_16:
    case UFS_OP_REPORT_LUNS: return true;
    case UFS_OP_SYNCHRONIZE_CACHE_10:
      for (int i = 1; i < 10; i++) if (cdb[i]) return false;
      return true;
    case UFS_OP_READ_CAPACITY_16: return (cdb[1] & 0x1f) == 0x10;
    default: return false;
  }
}

// 传输请求描述符（UTRD）和请求 UPIU 的公共部分
static void build(uint8_t *page, uint64_t page_pa, uint8_t type, uint8_t flags, uint8_t lun, uint32_t length, bool write) {
  // 描述符 32 字节，它后面是列表里其他槽的位置，可能正在使用，不能清除
  fill(page, 0, 32);
  fill(page + UFS_REQUEST_OFFSET, 0, UFS_PAGE_SIZE - UFS_REQUEST_OFFSET);
  uint32_t direction = !length ? DIRECTION_NONE : write ? DIRECTION_TO_DEVICE : DIRECTION_FROM_DEVICE;
  put_le32(page + 0, 1u << 28 | direction << 25); // UFS 存储命令，不加密，不产生中断
  put_le32(page + 8, OCS_INVALID);
  put_le32(page + 16, (uint32_t)(page_pa + UFS_REQUEST_OFFSET));
  put_le32(page + 20, (uint32_t)((page_pa + UFS_REQUEST_OFFSET) >> 32));
  // 长度和偏移都以 4 字节为单位
  put_le32(page + 24, (uint32_t)(UFS_RESPONSE_OFFSET - UFS_REQUEST_OFFSET) / 4 << 16 | UFS_RESPONSE_SIZE / 4);
  put_le32(page + 28, (uint32_t)(UFS_PRDT_OFFSET - UFS_REQUEST_OFFSET) / 4 << 16 | (length ? 1 : 0));
  uint8_t *upiu = page + UFS_REQUEST_OFFSET;
  upiu[0] = type;
  upiu[1] = flags;
  upiu[2] = lun;
  // 控制器写回之前，响应区的类型是 0x3f，不会被误认为有效响应
  page[UFS_RESPONSE_OFFSET] = 0x3f;
}

bool ufs_prepare_nop(void *page, uint64_t page_pa) {
  if (page_pa & (UFS_PAGE_SIZE - 1)) return false;
  build((uint8_t *)page, page_pa, UPIU_NOP_OUT, 0, 0, 0, false);
  return ufs_guard(page, page_pa, 0);
}

bool ufs_prepare(void *memory, uint64_t page_pa, const struct ufs_command *c, uint8_t lun, uint64_t data_pa,
                 const struct ufs_window *writable) {
  uint8_t *page = (uint8_t *)memory;
  if ((page_pa & (UFS_PAGE_SIZE - 1)) || !opcode_allowed(c->cdb) || c->length > UFS_MAX_TRANSFER ||
      (c->length & 3) || (data_pa & 3)) return false;
  bool write = is_write(c->cdb);
  build(page, page_pa, UPIU_COMMAND, !c->length ? 0 : write ? UPIU_FLAG_WRITE : UPIU_FLAG_READ, lun, c->length, write);
  uint8_t *upiu = page + UFS_REQUEST_OFFSET;
  put_be32(upiu + 12, c->length);
  for (int i = 0; i < 16; i++) upiu[16 + i] = c->cdb[i];
  if (c->length) {
    uint8_t *prdt = page + UFS_PRDT_OFFSET;
    put_le32(prdt + 0, (uint32_t)data_pa);
    put_le32(prdt + 4, (uint32_t)(data_pa >> 32));
    put_le32(prdt + 12, c->length - 1);
  }
  return ufs_guard(page, page_pa, writable);
}

bool ufs_guard(const void *memory, uint64_t page_pa, const struct ufs_window *writable) {
  const uint8_t *page = (const uint8_t *)memory, *upiu = page + UFS_REQUEST_OFFSET, *prdt = page + UFS_PRDT_OFFSET;
  uint32_t head = le32(page), direction = head >> 25 & 3, entries = le32(page + 28) & 0xffff;
  if (head >> 28 != 1 || (head & (1u << 23)) || le64(page + 16) != page_pa + UFS_REQUEST_OFFSET) return false;
  if (upiu[0] == UPIU_NOP_OUT) return direction == DIRECTION_NONE && !entries && !upiu[1];
  // 查询请求（0x16）能修改描述符、属性和标志，这里一律不放行
  if (upiu[0] != UPIU_COMMAND || !opcode_allowed(upiu + 16)) return false;
  uint32_t length = be32(upiu + 12);
  bool write = is_write(upiu + 16);
  if (write && !write_allowed(upiu + 16, length, upiu[2], writable)) return false;
  if (length && upiu[16] == UFS_OP_SYNCHRONIZE_CACHE_10) return false;
  if (!length) return direction == DIRECTION_NONE && !entries && !upiu[1];
  return direction == (write ? DIRECTION_TO_DEVICE : DIRECTION_FROM_DEVICE) &&
         upiu[1] == (write ? UPIU_FLAG_WRITE : UPIU_FLAG_READ) && entries == 1 &&
         length <= UFS_MAX_TRANSFER && le32(prdt + 12) == length - 1;
}

enum ufs_status ufs_decode(const void *memory, struct ufs_result *r) {
  const uint8_t *page = (const uint8_t *)memory;
  const uint8_t *upiu = page + UFS_REQUEST_OFFSET, *answer = page + UFS_RESPONSE_OFFSET;
  fill((uint8_t *)r, 0, sizeof *r);
  r->ocs = page[8] & 0x0f;
  if (r->ocs == OCS_INVALID) return UFS_PENDING;
  if (r->ocs != OCS_SUCCESS) return UFS_HOST_ERROR;
  uint8_t expected = upiu[0] == UPIU_NOP_OUT ? UPIU_NOP_IN : UPIU_RESPONSE;
  if ((answer[0] & 0x3f) != expected || answer[3] != upiu[3]) return UFS_BAD_RESPONSE;
  r->response = answer[6];
  if (expected == UPIU_NOP_IN) return r->response ? UFS_TARGET_FAILURE : UFS_OK;
  if (answer[2] != upiu[2]) return UFS_BAD_RESPONSE;
  // 有的设备在 SCSI 状态不为 0 时也把 response 置为失败，所以先看 SCSI 状态
  r->scsi_status = answer[7];
  if (r->response && !r->scsi_status) return UFS_TARGET_FAILURE;
  if (r->scsi_status == 0x02) {
    uint32_t segment = be16(answer + 10), sense = segment >= 2 ? be16(answer + 32) : 0;
    const uint8_t *s = answer + 34;
    if (sense + 2 <= segment && sense + 34 <= UFS_RESPONSE_SIZE) {
      uint8_t format = s[0] & 0x7f;
      if ((format == 0x70 || format == 0x71) && sense >= 14) {
        r->sense_key = s[2] & 0x0f; r->asc = s[12]; r->ascq = s[13];
      } else if ((format == 0x72 || format == 0x73) && sense >= 4) {
        r->sense_key = s[1] & 0x0f; r->asc = s[2]; r->ascq = s[3];
      }
    }
    return r->sense_key == 0x06 ? UFS_UNIT_ATTENTION : UFS_CHECK_CONDITION;
  }
  if (r->scsi_status == 0x08 || r->scsi_status == 0x28) return UFS_BUSY_RETRY; // BUSY、TASK SET FULL
  if (r->scsi_status) return UFS_CHECK_CONDITION;
  uint32_t length = be32(upiu + 12), residual = be32(answer + 12);
  bool overflow = answer[1] & 0x40, underflow = answer[1] & 0x20;
  if (overflow || (underflow && residual > length)) return UFS_BAD_RESPONSE;
  r->transferred = underflow ? length - residual : length;
  return r->transferred == length ? UFS_OK : UFS_SHORT_READ;
}

const char *ufs_status_name(enum ufs_status s) {
  switch (s) {
    case UFS_OK: return "ok";
    case UFS_PENDING: return "no completion";
    case UFS_HOST_ERROR: return "host error";
    case UFS_BAD_RESPONSE: return "bad response";
    case UFS_TARGET_FAILURE: return "target failure";
    case UFS_UNIT_ATTENTION: return "unit attention";
    case UFS_BUSY_RETRY: return "busy";
    case UFS_CHECK_CONDITION: return "check condition";
    case UFS_SHORT_READ: return "short read";
    case UFS_NOT_SENT: return "not sent, the storage is closing";
  }
  return "?";
}

// ---- 返回数据 ----

bool ufs_parse_capacity(const uint8_t *data, uint32_t length, struct ufs_capacity *c) {
  if (length < 12) return false;
  uint64_t last = be64(data);
  uint32_t size = be32(data + 8);
  if (last == UINT64_MAX || (size != 512 && size != 1024 && size != 2048 && size != 4096)) return false;
  if (last + 1 > UINT64_MAX / size) return false;
  c->blocks = last + 1;
  c->block_size = size;
  return true;
}

static void copy_text(char *out, const uint8_t *in, unsigned n) {
  for (unsigned i = 0; i < n; i++) out[i] = in[i] >= 0x20 && in[i] < 0x7f ? (char)in[i] : ' ';
  while (n && out[n - 1] == ' ') n--;
  out[n] = 0;
}

bool ufs_parse_inquiry(const uint8_t *data, uint32_t length, struct ufs_identity *id) {
  if (length < 36) return false;
  id->type = data[0] & 0x1f;
  copy_text(id->vendor, data + 8, 8);
  copy_text(id->product, data + 16, 16);
  copy_text(id->revision, data + 32, 4);
  return true;
}

int ufs_parse_luns(const uint8_t *data, uint32_t length, uint32_t *bitmap) {
  *bitmap = 0;
  if (length < 8) return -1;
  uint32_t bytes = be32(data);
  if (bytes & 7 || bytes > length - 8) return -1;
  int count = 0;
  for (uint32_t at = 8; at < 8 + bytes; at += 8) {
    // 普通逻辑单元使用外设寻址，编号在第二个字节；知名逻辑单元的首字节是 0xc1
    if (data[at] || data[at + 1] >= 32) continue;
    if (!(*bitmap >> data[at + 1] & 1)) count++;
    *bitmap |= 1u << data[at + 1];
  }
  return count;
}

uint32_t ufs_crc32(const uint8_t *data, size_t length) {
  uint32_t crc = UINT32_MAX;
  while (length--) {
    crc ^= *data++;
    for (int i = 0; i < 8; i++) crc = crc >> 1 ^ (crc & 1 ? 0xedb88320u : 0);
  }
  return ~crc;
}

bool ufs_gpt_header(const uint8_t *h, uint32_t block_size, uint64_t lu_blocks, struct ufs_gpt *g) {
  static const char signature[] = "EFI PART";
  if (block_size < 512 || block_size > UFS_MAX_BLOCK_SIZE || lu_blocks < 3) return false;
  for (int i = 0; i < 8; i++) if (h[i] != (uint8_t)signature[i]) return false;
  uint32_t size = le32(h + 12);
  if (size < 92 || size > block_size) return false;
  // 计算校验和时，校验和字段本身按 0 处理
  uint8_t copy[UFS_MAX_BLOCK_SIZE > 512 ? 512 : UFS_MAX_BLOCK_SIZE];
  if (size > sizeof copy) return false;
  for (uint32_t i = 0; i < size; i++) copy[i] = i >= 16 && i < 20 ? 0 : h[i];
  if (ufs_crc32(copy, size) != le32(h + 16) || le64(h + 24) != 1) return false;
  g->first_usable = le64(h + 40);
  g->last_usable = le64(h + 48);
  g->table_lba = le64(h + 72);
  g->entry_count = le32(h + 80);
  g->entry_size = le32(h + 84);
  g->table_crc = le32(h + 88);
  if (g->entry_size < 128 || g->entry_size > 1024 || (g->entry_size & (g->entry_size - 1)) || !g->entry_count ||
      g->entry_count > UFS_MAX_TRANSFER / g->entry_size) return false;
  g->table_blocks = (g->entry_count * g->entry_size + block_size - 1) / block_size;
  return g->first_usable <= g->last_usable && g->last_usable < lu_blocks && g->table_lba >= 2 &&
         g->table_lba < g->first_usable && g->table_blocks <= g->first_usable - g->table_lba;
}

bool ufs_gpt_table_valid(const struct ufs_gpt *g, const uint8_t *table, size_t length) {
  size_t bytes = (size_t)g->entry_count * g->entry_size;
  return length >= bytes && ufs_crc32(table, bytes) == g->table_crc;
}

int ufs_gpt_partition(const struct ufs_gpt *g, const uint8_t *table, uint32_t index, struct ufs_partition *p) {
  if (index >= g->entry_count) return -1;
  const uint8_t *e = table + (size_t)index * g->entry_size;
  uint8_t used = 0;
  for (int i = 0; i < 16; i++) used |= p->type[i] = e[i];
  if (!used) return 0;
  p->first = le64(e + 32);
  p->last = le64(e + 40);
  int n = 0;
  for (; n < 36; n++) {
    uint32_t ch = e[56 + 2 * n] | (uint32_t)e[57 + 2 * n] << 8;
    if (!ch) break;
    p->name[n] = ch >= 0x20 && ch < 0x7f ? (char)ch : '?';
  }
  p->name[n] = 0;
  return p->first >= g->first_usable && p->first <= p->last && p->last <= g->last_usable ? 1 : -1;
}

bool ufs_gpt_exclusive(const struct ufs_gpt *g, const uint8_t *table, uint32_t index, uint64_t first, uint64_t blocks) {
  struct ufs_partition own;
  if (!blocks || ufs_gpt_partition(g, table, index, &own) <= 0 || first < own.first || first > own.last || blocks > own.last - first + 1) return false;
  for (uint32_t i = 0; i < g->entry_count; i++) {
    struct ufs_partition p;
    // 越界的分区也算：它声称占用的位置同样不能写
    if (i == index || !ufs_gpt_partition(g, table, i, &p)) continue;
    if (p.first > p.last || (p.first < first + blocks && p.last >= first)) return false;
  }
  return true;
}
