// SPDX-License-Identifier: MIT
// 测试用：把屏幕上的画面存成 BMP 文件，宽高各缩小一半。没有人在平板旁边时，用它查看结果。
// 文件是数据分区里的 /private/var/gts7l-shot-NN.bmp，由 src/remote/shots.py 在 TWRP 里取回
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include "../Common/Registers.h"

#define LOG(format, ...) IOLog("Gts7lScreenshot: " format "\n", ##__VA_ARGS__)

extern "C" {
void gts7l_screenshot(uint32_t number);
uint64_t gts7l_scanout_offset(void);   // Scanout.cpp：正在显示的那一块画面离第一块多远
bool gts7l_camera_was_live(void);      // Gts7lCamera：这次开机用过真正的镜头
}

namespace {
struct __attribute__((packed)) BmpHeader {
  char magic[2];
  uint32_t fileBytes, reserved, dataOffset, infoBytes;
  int32_t width, height;                 // 高度为负表示从上往下
  uint16_t planes, bits;
  uint32_t compression, imageBytes, unused[4];
};
static_assert(sizeof(BmpHeader) == 54, "BMP header");

// 相邻四个像素取平均，细的笔画才不会消失
void shrink(const uint32_t *upper, const uint32_t *lower, uint32_t *out, uint32_t width) {
  for (uint32_t x = 0; x < width; x++, upper += 2, lower += 2) {
    constexpr uint32_t mask = 0x3f3f3f3f;
    out[x] = (upper[0] >> 2 & mask) + (upper[1] >> 2 & mask) + (lower[0] >> 2 & mask) + (lower[1] >> 2 & mask);
  }
}

int store(uint32_t number, const uint8_t *data, uint32_t bytes) {
  char path[64];
  snprintf(path, sizeof(path), "/private/var/gts7l-shot-%02u.bmp", number);
  vfs_context_t context = vfs_context_kernel();
  vnode_t file = nullptr;
  int error = vnode_open(path, O_CREAT | O_TRUNC | FWRITE, 0644, VNODE_LOOKUP_NOFOLLOW, &file, context), left = 0;
  if (error) return error;
  error = vn_rdwr(UIO_WRITE, file, reinterpret_cast<caddr_t>(const_cast<uint8_t *>(data)), static_cast<int>(bytes), 0, UIO_SYSSPACE,
                  IO_NODELOCKED | IO_SYNC, vfs_context_ucred(context), &left, vfs_context_proc(context));
  const int closed = vnode_close(file, FWRITE, context);
  return error ? error : left ? EIO : closed;
}

void capture(void *parameter, wait_result_t) {
  const auto number = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(parameter));
  PE_Video video = {};
  if (PE_current_console(&video) || !video.v_baseAddr || video.v_depth != 32) return LOG("no picture");
  const uint32_t row = static_cast<uint32_t>(video.v_rowBytes), width = static_cast<uint32_t>(video.v_width / 2), height = static_cast<uint32_t>(video.v_height / 2);
  const uint32_t bytes = sizeof(BmpHeader) + width * height * 4;
  auto *out = static_cast<uint8_t *>(IOMallocData(bytes)), *rows = static_cast<uint8_t *>(IOMallocData(2 * row));
  IOMemoryMap *map = nullptr;
  if (IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr + gts7l_scanout_offset(), static_cast<uint64_t>(row) * video.v_height)) {
    map = memory->map(kIOMapWriteCombineCache | kIOMapReadOnly);
    memory->release();
  }
  if (out && rows && map) {
    const BmpHeader header = {{'B', 'M'}, bytes, 0, sizeof(BmpHeader), 40, static_cast<int32_t>(width), -static_cast<int32_t>(height), 1, 32, 0, width * height * 4, {}};
    memcpy(out, &header, sizeof(header));
    auto *source = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    static uint32_t line[4096];
    for (uint32_t y = 0; y < height && width <= 4096; y++) {
      memcpy(rows, source + 2ull * y * row, 2 * row);   // 显存不经过缓存，先整行读出来
      shrink(reinterpret_cast<uint32_t *>(rows), reinterpret_cast<uint32_t *>(rows + row), line, width);
      memcpy(out + sizeof(header) + static_cast<uint64_t>(y) * width * 4, line, width * 4);
    }
    // 截图会被取回电脑，不能带上镜头拍到的人和房间。关掉相机之后屏幕上仍可能留着画面，所以用过一次就不再存
    if (gts7l_camera_was_live()) LOG("%u: not stored, the real camera was used", number);
    else {
      const int error = store(number, out, bytes);
      LOG("%u: %u bytes, error %d", number, bytes, error);
    }
  } else LOG("%u: no memory", number);
  OSSafeReleaseNULL(map);
  if (out) IOFreeData(out, bytes);
  if (rows) IOFreeData(rows, 2 * row);
}
}  // namespace

// 写文件可能要等，不占用调用者的线程。调用者隔几秒才调用一次
extern "C" void gts7l_screenshot(uint32_t number) {
  thread_t thread;
  if (kernel_thread_start(capture, reinterpret_cast<void *>(static_cast<uintptr_t>(number)), &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
