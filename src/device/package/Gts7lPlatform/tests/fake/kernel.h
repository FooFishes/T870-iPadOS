// SyscallTrace.cpp 用到的内核接口，供 syscall_trace_test.cpp 在电脑上编译它。各个内核头文件在这里都换成这一个。
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

#define NSEC_PER_SEC 1000000000ull
#define KERN_SUCCESS 0
#undef PAGE_SIZE
#define PAGE_SIZE 0x4000

typedef struct proc *proc_t;
typedef struct task *task_t;
typedef struct thread *thread_t;
typedef struct lock IOSimpleLock;
typedef int wait_result_t;
struct xsw_usage { uint64_t xsu_total, xsu_avail, xsu_used; };
struct proc_taskinfo { uint64_t pti_total_user, pti_total_system; int pti_faults; };

void IOLog (const char *format, ...);
void IOSleep (unsigned milliseconds);
void *IOMallocZero (size_t size);
IOSimpleLock *IOSimpleLockAlloc (void);
void IOSimpleLockLock (IOSimpleLock *lock);
void IOSimpleLockUnlock (IOSimpleLock *lock);
int kernel_thread_start (void (*entry) (void *, wait_result_t), void *context, thread_t *thread);

extern "C" {
void     thread_deallocate (thread_t thread);
thread_t current_thread (void);
uint64_t mach_absolute_time (void);
void     absolutetime_to_nanoseconds (uint64_t time, uint64_t *nanoseconds);
proc_t   proc_find (int pid);
int      proc_rele (proc_t p);
int      proc_selfpid (void);
void     proc_selfname (char *name, int size);
void     proc_name (int pid, char *name, int size);
int      copyin (uint64_t from, void *to, size_t size);
int      copyinstr (uint64_t from, void *to, size_t size, size_t *length);
int      PE_parse_boot_argn (const char *name, void *value, int size);
int      scnprintf (char *text, size_t size, const char *format, ...);
int      kernel_sysctlbyname (const char *name, void *old, size_t *size, void *value, size_t length);
char     *strnstr (const char *text, const char *wanted, size_t size);
}
