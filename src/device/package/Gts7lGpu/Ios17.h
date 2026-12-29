// SPDX-License-Identifier: MIT
// 上游的 GPU 组件按新版内核编写。iPadOS 17 的内核只区分“允许”和“禁止”使用 GPU，没有后台、节能这两种角色
#pragma once
#include <kern/task.h>
#include <sys/resource.h>
#ifndef PRIO_DARWIN_GPU_BACKGROUND
#define PRIO_DARWIN_GPU_BACKGROUND 0x100  // 不会出现的值
#define PRIO_DARWIN_GPU_UTILITY 0x101
#endif
#ifndef PRIO_DARWIN_GPU_ALLOW
#define PRIO_DARWIN_GPU_ALLOW 0x1
#define PRIO_DARWIN_GPU_DENY 0x2
#endif
extern "C" boolean_t task_is_gpu_denied(task_t task);
static inline int task_get_gpu_role(task_t task) { return task_is_gpu_denied(task) ? PRIO_DARWIN_GPU_DENY : PRIO_DARWIN_GPU_ALLOW; }
