// UFS 传输的协议部分：构造请求、解码结果、解析容量和 GPT。
// 纯 C，不依赖内核，可以在电脑上直接测试。
// 依据 JEDEC UFSHCI 3.0（JESD223）、UFS 3.1（JESD220）、SBC/SPC 和 UEFI 规范的 GPT 一章。
#ifndef GTS7L_UFS_CORE_H
#define GTS7L_UFS_CORE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- 控制器寄存器（UFSHCI 第 5 章）----
enum {
  UFS_REG_CAP = 0x00, UFS_REG_VER = 0x08, UFS_REG_AHIT = 0x18, UFS_REG_IS = 0x20, UFS_REG_IE = 0x24,
  UFS_REG_HCS = 0x30, UFS_REG_HCE = 0x34, UFS_REG_UECPA = 0x38, UFS_REG_UECDL = 0x3c, UFS_REG_UECN = 0x40,
  UFS_REG_UECT = 0x44, UFS_REG_UECDME = 0x48, UFS_REG_UTRLBA = 0x50, UFS_REG_UTRLBAU = 0x54,
  UFS_REG_UTRLDBR = 0x58, UFS_REG_UTRLCLR = 0x5c, UFS_REG_UTRLRSR = 0x60, UFS_REG_UTMRLDBR = 0x78,
  UFS_REG_UICCMD = 0x90, UFS_REG_UCMDARG1 = 0x94, UFS_REG_UCMDARG2 = 0x98, UFS_REG_UCMDARG3 = 0x9c,
};
#define UFS_CAP_64BIT (1u << 24)
#define UFS_HCS_DEVICE_PRESENT (1u << 0)
#define UFS_HCS_LIST_READY (1u << 1)
#define UFS_HCS_UIC_READY (1u << 3)
#define UFS_IS_UIC_DONE (1u << 10)
// 设备致命、UTP 协议、控制器致命、总线致命、加密引擎致命
#define UFS_IS_FATAL ((1u << 11) | (1u << 12) | (1u << 16) | (1u << 17) | (1u << 18))
// 只读取链路参数，不提供 DME_SET 等会改变链路的命令
#define UFS_UIC_DME_GET 0x01u

// ---- 接管固件留下的控制器之前的检查 ----
struct ufs_snapshot {
  bool has_gcc, has_smmu;
  uint32_t gdsc, ahb, axi, aggre, unipro;          // GCC
  uint32_t cap, version, hce, hcs, doorbell, task_doorbell; // UFSHCI
};
enum ufs_verdict {
  UFS_ADOPT_OK = 0,
  UFS_ADOPT_POWER_OFF,      // 供电域关闭，访问控制器会挂死总线
  UFS_ADOPT_CLOCK_OFF,      // 寄存器时钟未使能，同上
  UFS_ADOPT_DEAD_BUS,       // 读到全 1
  UFS_ADOPT_DISABLED,       // HCE = 0
  UFS_ADOPT_NO_LINK,        // 链路上没有设备
  UFS_ADOPT_NOT_READY,      // 请求队列未就绪
  UFS_ADOPT_BUSY,           // 固件还有未完成的请求
};
// 只看 GCC 的值，通过之后才能读控制器寄存器
enum ufs_verdict ufs_check_clocks(const struct ufs_snapshot *s);
enum ufs_verdict ufs_check_host(const struct ufs_snapshot *s);
const char *ufs_verdict_name(enum ufs_verdict v);

enum ufs_stream { UFS_STREAM_BYPASS = 0, UFS_STREAM_TRANSLATED, UFS_STREAM_FAULT };
// ARM SMMUv2 对一个 stream ID 的处理方式。smr/s2cr 是 count 组寄存器的值
enum ufs_stream ufs_smmu_stream(uint32_t scr0, const uint32_t *smr, const uint32_t *s2cr, unsigned count,
                                uint16_t sid, int *matched);
const char *ufs_stream_name(enum ufs_stream s);

// 上下文 bank 的寄存器页在 SMMU 中的偏移
uint32_t ufs_smmu_bank_offset(uint32_t id1, unsigned bank);
// 只有一条有效的条目使用这个上下文
bool ufs_smmu_bank_exclusive(const uint32_t *smr, const uint32_t *s2cr, unsigned count, unsigned bank);

// ---- 请求 ----
// 命令页（4 KiB，物理连续，非缓存）的布局。开头是请求描述符，用法见 UfsPort.h
enum {
  UFS_PAGE_SIZE = 4096,
  UFS_REQUEST_OFFSET = 0x400,  // 请求 UPIU，要求 128 字节对齐
  UFS_RESPONSE_OFFSET = 0x600, UFS_RESPONSE_SIZE = 0x200,
  UFS_PRDT_OFFSET = 0x800,
  UFS_MAX_TRANSFER = 0x40000,  // 单个 PRDT 项的上限，256 KiB
  UFS_MAX_BLOCK_SIZE = 4096,
};
// 本驱动能够发出的全部 SCSI 命令。会改变介质的只有两条 WRITE，而且只能写进 ufs_window
enum ufs_opcode {
  UFS_OP_TEST_UNIT_READY = 0x00,
  UFS_OP_INQUIRY = 0x12,
  UFS_OP_READ_10 = 0x28,
  UFS_OP_WRITE_10 = 0x2a,
  UFS_OP_SYNCHRONIZE_CACHE_10 = 0x35, // 仅整个逻辑单元，把设备缓存写入闪存
  UFS_OP_READ_16 = 0x88,
  UFS_OP_WRITE_16 = 0x8a,
  UFS_OP_READ_CAPACITY_16 = 0x9e, // 仅服务动作 0x10
  UFS_OP_REPORT_LUNS = 0xa0,
};
#define UFS_LUN_REPORT_LUNS 0x81u // 知名逻辑单元 REPORT LUNS

struct ufs_command {
  uint8_t cdb[16];
  uint32_t length; // 传输的字节数，0 表示没有数据阶段
};
// 唯一允许写入的范围。没有窗口（空指针或 blocks 为 0）时不能写入
struct ufs_window {
  uint64_t first, blocks;
  uint32_t block_size;
  uint8_t lun;
};
void ufs_cmd_test_unit_ready(struct ufs_command *c);
void ufs_cmd_inquiry(struct ufs_command *c, uint8_t length);
void ufs_cmd_read_capacity(struct ufs_command *c);
void ufs_cmd_report_luns(struct ufs_command *c, uint32_t length);
// 超出 lu_blocks、长度为 0 或超过 UFS_MAX_TRANSFER 时返回 false
bool ufs_cmd_read(struct ufs_command *c, uint64_t lba, uint32_t blocks, uint32_t block_size, uint64_t lu_blocks);
bool ufs_cmd_write(struct ufs_command *c, uint64_t lba, uint32_t blocks, uint32_t block_size, uint64_t lu_blocks);
void ufs_cmd_synchronize_cache(struct ufs_command *c);

// 在命令页里填好一个请求。返回 false 时没有生成可以发出的请求
bool ufs_prepare_nop(void *page, uint64_t page_pa);
bool ufs_prepare(void *page, uint64_t page_pa, const struct ufs_command *c, uint8_t lun, uint64_t data_pa, const struct ufs_window *writable);
// 敲门铃之前的最后一道检查：重新读取命令页，只放行上面列出的请求，写入必须整个落在 writable 里
bool ufs_guard(const void *page, uint64_t page_pa, const struct ufs_window *writable);

enum ufs_status {
  UFS_OK = 0,
  UFS_PENDING,         // 控制器还没有写回结果
  UFS_HOST_ERROR,      // OCS 报错
  UFS_BAD_RESPONSE,    // 响应与请求对不上
  UFS_TARGET_FAILURE,
  UFS_UNIT_ATTENTION,  // 上电或复位后的首次通知，重发即可
  UFS_BUSY_RETRY,
  UFS_CHECK_CONDITION,
  UFS_SHORT_READ,
  UFS_NOT_SENT,        // 收尾的期限已过，没有发出
};
struct ufs_result {
  uint8_t ocs, response, scsi_status, sense_key, asc, ascq;
  uint32_t transferred;
};
enum ufs_status ufs_decode(const void *page, struct ufs_result *r);
const char *ufs_status_name(enum ufs_status s);

// ---- 返回数据 ----
struct ufs_capacity { uint64_t blocks; uint32_t block_size; };
bool ufs_parse_capacity(const uint8_t *data, uint32_t length, struct ufs_capacity *c);
struct ufs_identity { uint8_t type; char vendor[9], product[17], revision[5]; };
bool ufs_parse_inquiry(const uint8_t *data, uint32_t length, struct ufs_identity *id);
// 普通逻辑单元的位图，返回个数，数据无效时返回 -1
int ufs_parse_luns(const uint8_t *data, uint32_t length, uint32_t *bitmap);

struct ufs_gpt {
  uint64_t first_usable, last_usable, table_lba;
  uint32_t entry_count, entry_size, table_crc, table_blocks;
};
struct ufs_partition { uint64_t first, last; uint8_t type[16]; char name[37]; };
uint32_t ufs_crc32(const uint8_t *data, size_t length);
// header 是 LBA 1 的一整块
bool ufs_gpt_header(const uint8_t *header, uint32_t block_size, uint64_t lu_blocks, struct ufs_gpt *g);
bool ufs_gpt_table_valid(const struct ufs_gpt *g, const uint8_t *table, size_t length);
// 1 有效分区，0 空项，-1 越界
int ufs_gpt_partition(const struct ufs_gpt *g, const uint8_t *table, uint32_t index, struct ufs_partition *p);
// 从 first 起的 blocks 块整个在第 index 项里，并且不与其他任何一项重叠
bool ufs_gpt_exclusive(const struct ufs_gpt *g, const uint8_t *table, uint32_t index, uint64_t first, uint64_t blocks);

#ifdef __cplusplus
}
#endif
#endif
