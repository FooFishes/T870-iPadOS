/* SPDX-License-Identifier: MIT */
/* 由安全世界（TrustZone）核对签名后启动的固件，以及调用安全世界的编号。只做计算，不访问硬件。
 * 高通把一个 ELF 拆成几个文件：.mdt 是文件头和签名，.bNN 是各段内容。GPU 只用到有一个可加载段的 a650_zap。 */
#ifndef GTS7L_SECURE_FIRMWARE_H
#define GTS7L_SECURE_FIRMWARE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* 外设认证服务（PAS）的命令 */
enum { SECURE_PAS_INIT_IMAGE = 1, SECURE_PAS_MEM_SETUP = 2, SECURE_PAS_AUTH_AND_RESET = 5, SECURE_PAS_IS_SUPPORTED = 7 };
/* 调用的编号：SMC64、可以被打断的调用、由芯片厂商定义、服务 2 */
static inline uint32_t secure_pas_function(uint32_t command) { return 0x42000000u | 2u << 8 | (command & 0xff); }
/* 询问安全世界是否提供某个调用（服务 6 的命令 1），参数是去掉调用方式两位以后的编号 */
static const uint32_t secure_info_function = 0x42000601u;
static inline uint32_t secure_call_name(uint32_t function) { return function & 0x3f00ffffu; }
/* 参数的个数；第二个参数是指向可读写内存的地址时 buffer 为 1 */
static inline uint32_t secure_arguments(unsigned count, int buffer) { return (count & 15) | (buffer ? 2u << 6 : 0); }

struct secure_image { uint32_t segment, offset, bytes, reserved; };  /* 段的序号、在保留内存里的位置、内容长度、交给安全世界的长度 */
/* mdt 有错、段的内容与 segment_bytes 不符或保留内存 region_bytes 放不下时返回 0 */
int secure_image_plan(const uint8_t *mdt, size_t mdt_bytes, size_t segment_bytes, uint32_t region_bytes, struct secure_image *out);
#ifdef __cplusplus
}
#endif
#endif
