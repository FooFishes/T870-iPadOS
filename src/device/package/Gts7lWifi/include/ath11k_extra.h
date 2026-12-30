// ath11k 用到、而上游适配层（为 ath12k 写的）没有提供的 Linux 接口。没有设备树、没有休眠的主机上，相应的查询都回答“没有”
#pragma once
#include "lx_pci.h"

typedef unsigned long kernel_ulong_t;
#define swab32(x) __builtin_bswap32(x)
#define prefetch(p) __builtin_prefetch(p)
static inline void memset32(u32 *to, u32 value, size_t count) { while (count--) *to++ = value; }

// 这块内存对网卡和处理器是一致的，两种分配方式没有区别
#define dma_alloc_noncoherent(d, n, bus, dir, flags) lx_dma_alloc(d, n, bus)
#define dma_free_noncoherent(d, n, p, bus, dir) lx_dma_free(d, n, p, bus)

#define of_property_present(node, name) 0
#define of_find_node_by_type(from, type) ((struct device_node *)0)
#define of_machine_is_compatible(name) 0
#define of_reserved_mem_region_to_resource(node, index, resource) (-ENOENT)
#define resource_size(r) ((r)->end - (r)->start + 1)
#define devm_ioremap(d, address, size) ((void *)0)

struct dmi_strmatch { const char *text; };
struct dmi_system_id { struct dmi_strmatch matches[4]; void *driver_data; };
#define DMI_MATCH(field, value) {value}
#define dmi_first_match(list) ((void)(list), (const struct dmi_system_id *)0)
#define PM_HIBERNATION_PREPARE 1
#define PM_POST_HIBERNATION 2
#define PM_SUSPEND_PREPARE 3
#define PM_POST_SUSPEND 4
#define PM_POST_RESTORE 6
#define unregister_pm_notifier(n) ((void)(n), 0)

// 网卡没有自己的地址时由 Gts7lWifi 给出
int gts7l_wifi_address(u8 *address);
#define device_get_mac_address(d, address) gts7l_wifi_address(address)
#define sockaddr_unsized sockaddr

// 适配层把它定义为空，因为 ath12k 另有入口
#undef module_init
#define module_init(f) int lx_init_##f(void) { return f(); }
