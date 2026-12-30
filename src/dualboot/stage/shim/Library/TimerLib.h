// SPDX-License-Identifier: MIT
#pragma once
void delay_us(uint32_t us);
static inline UINTN MicroSecondDelay(UINTN us) { delay_us((uint32_t)us); return us; }
