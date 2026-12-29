/* SPDX-License-Identifier: MIT */
#include "GpuStreams.h"

int gpu_smr_overlaps(uint32_t smr, uint16_t id, uint16_t mask) {
  uint32_t ignored = (smr >> 16 & 0x7fff) | mask;
  return (smr & GPU_SMR_VALID) && !(((smr ^ id) & 0x7fff) & ~ignored);
}

int gpu_stream_slot(const uint32_t *smr, unsigned count, uint16_t id, uint16_t mask) {
  int empty = -2;
  for (unsigned i = 0; i < count; i++) {
    if (!(smr[i] & GPU_SMR_VALID)) {
      if (empty < 0) empty = (int)i;
    } else if (gpu_smr_overlaps(smr[i], id, mask)) {
      int same = (smr[i] >> 16 & 0x7fff) == mask && !(((smr[i] ^ id) & 0x7fff) & ~(uint32_t)mask);
      return same ? (int)i : -1;
    }
  }
  return empty;
}

int gpu_bank_in_use(const uint32_t *smr, const uint32_t *s2cr, unsigned count, unsigned bank, int slot) {
  for (unsigned i = 0; i < count; i++)
    if ((int)i != slot && (smr[i] & GPU_SMR_VALID) && (s2cr[i] & GPU_S2CR_TYPE) == GPU_S2CR_TRANSLATE && (s2cr[i] & 0xff) == bank) return 1;
  return 0;
}
