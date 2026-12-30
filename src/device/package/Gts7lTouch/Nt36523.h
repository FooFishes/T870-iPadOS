// NT36523 触摸芯片的数据格式。不访问硬件，驱动和测试共用。
//
// 芯片从自己的闪存启动，不需要下载固件。它在 I2C 上有两个地址：0x62 用于复位，0x01 用于读写内部的 24 位地址空间。
// 访问内部地址时，先写 {0xFF, 地址高 8 位, 地址中 8 位} 选页，之后每次传输的第一个字节是页内偏移。
// 格式取自三星公开的内核源码（nvt-ts），并在本机上用 tests/nvt-probe.c 核对。
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  NVT_ADDRESS = 0x01,
  NVT_RESET_ADDRESS = 0x62,
  NVT_REPORT_PAGE = 0x2FE00,
  NVT_REPORT_SIZE = 60,       // 页内偏移 0：手指数据，每一帧都是全部触点的快照。第一次中断之前这里是随机内容，之后随时可以重读
  NVT_STATE_OFFSET = 0x60,    // 1 字节：固件运行状态
  NVT_STATE_READY = 0xA0,     // 0xA0 到 0xAF 表示固件已启动
  NVT_INFO_OFFSET = 0x78,
  NVT_INFO_SIZE = 8,
  NVT_CONTACTS = 10,
};

struct nvt_info {
  uint8_t version, columns, rows;
  uint16_t width, height;     // 坐标的最大值
};

struct nvt_contact {
  uint8_t id;                 // 0 到 9，同一根手指从按下到抬起不变
  uint8_t size;               // 接触面的宽度
  uint16_t x, y;
};

// 校验并解析固件信息。校验不通过时返回 0
int nvt_parse_info(const uint8_t data[NVT_INFO_SIZE], struct nvt_info *info);

// 解析一次手指数据，返回按在屏幕上的手指数。没有出现在里面的手指就是已经抬起。
// 数据不合理（坐标越界、编号重复）时返回 -1，调用者应当丢弃这一帧，再读一次
int nvt_parse_report(const uint8_t data[NVT_REPORT_SIZE], const struct nvt_info *info, struct nvt_contact contacts[NVT_CONTACTS]);

#ifdef __cplusplus
}
#endif
