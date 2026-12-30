// SPDX-License-Identifier: MIT
// 图形核心从启动到对系统提供服务。GMU 和 GX 已经由 Gts7lGpu.cpp 启动。
// 地址空间、内存管理、进程隔离、提交和用户接口用上游的 drivers/Adreno740；命令环（A650Ring.cpp）、SMMU 上下文
// （A650SmmuContext.cpp）、核心的初始化（GpuCore.c）和这里的启动流程是自己写的。
#pragma once
#include "../Common/Registers.h"
#include <stddef.h>
#include <stdint.h>

struct GpuServiceWindows { const Registers *gpu, *gmu, *smmu; size_t smmuBytes; };
// 建立图形核心的地址空间，放入微码（去掉不属于微码的第一个字）。firmwareSlot 是固件原来登记 GPU 的位置，这里改用逐个登记
bool gpu_service_prepare(const GpuServiceWindows &windows, unsigned firmwareSlot, const uint8_t *microcode, size_t bytes);
// 设置核心，启动命令处理器并执行它的初始化命令
bool gpu_service_start_core();
// 离开安全模式（a650_zap 已经启动），并确认 GPU 能写内存、完成标志正常
bool gpu_service_leave_secure_mode();
// 接上图形核心的中断并用一次空提交验证。要在发布之前做：发布之后提交编号归公共组件管理。
// 收不到中断时公共组件会定时查看，仍然返回 true；提交的命令做不完，复位后也做不完，才返回 false
bool gpu_service_start_interrupts();
// 实测 GPU 的数据访问是否与 CPU 缓存保持一致，两个方向都通过才打开公共组件的一致内存。要在发布之前做。
// 返回 GPU 是否还在正常工作，与是否一致无关
bool gpu_service_test_coherence();
// 不再使用图形核心：停下命令处理器和总线，之前用过的内存都保留。画面改由 CPU 复制
void gpu_service_give_up();
// 定时调用，打印中断里记下的错误
void gpu_service_tick();
// 实测图形核心现在的频率，千赫兹。要用 2 毫秒
unsigned gpu_service_clock();
// 停下图形核心的总线，返回没有回应的步骤
unsigned gpu_service_halt();
// 故意让 GPU 停在一条永远等不到的命令上，再复位并确认它能继续工作。只用于测试
bool gpu_service_test_restart();
// 登记 NativeAdrenoGpu 服务。之后系统里的程序可以打开它
bool gpu_service_publish();
// 登记 iPadOS 的 Metal 能找到的 AGXAccelerator。它需要数据卷里的 Metal 插件
bool gpu_service_publish_metal();
// 命令处理器和 SMMU 的状态，出错时用
void gpu_service_log(const char *when);
