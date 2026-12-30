// 与 Objc.h 里的声明不同，所以单独一个文件。测试里被问到的只有：连接的 mediaType，麦克风节点的 clock。别的都没有答案
#include <stdint.h>
#include <string.h>
struct microphone_node { uint32_t type; const void *clock; };
const void *objc_msgSend(const void *target, const void *name) {
  if (!strcmp(name, "mediaType")) return (const void *)(uintptr_t)*(const uint32_t *)target;
  return strcmp(name, "clock") ? NULL : ((const struct microphone_node *)target)->clock;
}
