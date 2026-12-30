// SPDX-License-Identifier: MIT
#pragma once
#ifdef HOST_TEST
UINT32 MmioRead32(UINTN Address);
UINT32 MmioWrite32(UINTN Address, UINT32 Value);
#else
#include "../../Hardware.h"
static inline UINT32 MmioRead32(UINTN Address) { return read32(Address); }
static inline UINT32 MmioWrite32(UINTN Address, UINT32 Value) { write32(Address, Value); return Value; }
#endif
