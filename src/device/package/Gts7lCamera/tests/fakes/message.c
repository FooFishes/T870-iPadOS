// 与 Objc.h 里的声明不同，所以单独一个文件。测试里只有一种对象会被问到，只问 mediaType
#include <stdint.h>
const void *objc_msgSend(const void *target, const void *name) { (void)name; return (const void *)(uintptr_t)*(const uint32_t *)target; }
