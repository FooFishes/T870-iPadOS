/* SPDX-License-Identifier: MIT */
#include "DspImage.h"
#include "DspWords.h"

enum { headerBytes = 52, entryBytes = 32, loadable = 1, kindHash = 2, page = 4096 };

int dsp_image_plan(const uint8_t *mdt, size_t bytes, uint32_t region, struct dsp_image *out) {
  if (bytes < headerBytes || dsp_get32(mdt) != 0x464c457fu || mdt[4] != 1 || mdt[5] != 1 || dsp_get16(mdt + 42) != entryBytes) return 0;
  const uint32_t table = dsp_get32(mdt + 28), entries = dsp_get16(mdt + 44);
  if (table < headerBytes || table > bytes || entries > (bytes - table) / entryBytes) return 0;
  uint32_t lowest = 0xffffffffu, hash = 0;
  uint64_t end = 0;
  out->count = out->extent = out->relocatable = 0;
  for (uint32_t i = 0; i < entries; i++) {
    const uint8_t *p = mdt + table + entryBytes * i;
    const uint32_t type = dsp_get32(p), address = dsp_get32(p + 12), file = dsp_get32(p + 16), room = dsp_get32(p + 20), flags = dsp_get32(p + 24);
    if ((flags >> 24 & 7) == kindHash) { hash += file; continue; }
    if (type != loadable || !room) continue;
    if (file > room || out->count == DSP_SEGMENTS) return 0;
    if (flags >> 27 & 1) out->relocatable = 1;
    if (address < lowest) lowest = address;
    if ((uint64_t)address + room > end) end = (uint64_t)address + room;
    /* 插入到按地址排好的位置 */
    uint32_t at = out->count++;
    for (; at && out->segments[at - 1].offset > address; at--) out->segments[at] = out->segments[at - 1];
    out->segments[at] = (struct dsp_segment){i, address, file, room};
  }
  if (!out->count || !hash) return 0;
  end = (end + page - 1) & ~(uint64_t)(page - 1);
  if (end - lowest > region) return 0;
  out->extent = (uint32_t)(end - lowest);
  for (uint32_t i = 0; i < out->count; i++) {
    out->segments[i].offset -= lowest;
    if (out->segments[i].offset & 3) return 0;
    if (i && out->segments[i - 1].offset + out->segments[i - 1].room > out->segments[i].offset) return 0;
  }
  return 1;
}

const uint8_t *dsp_image_file(const uint8_t *archive, size_t bytes, uint32_t number, uint32_t *size) {
  if (bytes < 4) return NULL;
  const uint32_t count = dsp_get32(archive);
  if (count > (bytes - 4) / 12) return NULL;
  for (uint32_t i = 0; i < count; i++) {
    const uint8_t *entry = archive + 4 + 12 * i;
    if (dsp_get32(entry) != number) continue;
    const uint32_t at = dsp_get32(entry + 4), length = dsp_get32(entry + 8);
    if (at > bytes || length > bytes - at) return NULL;
    *size = length;
    return archive + at;
  }
  return NULL;
}
