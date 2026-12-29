/* SPDX-License-Identifier: MIT */
#include "SecureFirmware.h"

static uint32_t get16(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | get16(p + 2) << 16; }

int secure_image_plan(const uint8_t *mdt, size_t mdt_bytes, size_t segment_bytes, uint32_t region_bytes, struct secure_image *out) {
  if (mdt_bytes < 52 || get32(mdt) != 0x464c457fu || mdt[4] != 1 || mdt[5] != 1 || get16(mdt + 42) != 32) return 0;
  uint32_t table = get32(mdt + 28), count = get16(mdt + 44), found = 0;
  uint64_t headers = 0, hash = 0;
  if (table < 52 || table > mdt_bytes || count > (mdt_bytes - table) / 32) return 0;
  for (uint32_t i = 0; i < count; i++) {
    const uint8_t *p = mdt + table + 32 * i;
    uint32_t type = get32(p), address = get32(p + 12), file = get32(p + 16), size = get32(p + 20), flags = get32(p + 24), kind = flags >> 24 & 7;
    if (kind == 7) { headers += file; continue; }  /* 文件头本身 */
    if (kind == 2) { hash += file; continue; }     /* 签名 */
    if (type != 1 || !size) continue;
    /* 只支持一个可以放到任意位置的段，因此它总在保留内存的开头 */
    if (found++ || !(flags >> 27 & 1) || file > size || file != segment_bytes || !file || size > region_bytes) return 0;
    uint64_t end = ((uint64_t)address + size + 0xfff) & ~0xfffull;
    if (end - address > region_bytes) return 0;
    out->segment = i;
    out->offset = 0;
    out->bytes = file;
    out->reserved = (uint32_t)(end - address);
  }
  /* 文件头和签名应当正好占满 .mdt */
  return found == 1 && hash && headers >= table + 32 * (uint64_t)count && headers + hash == mdt_bytes;
}
