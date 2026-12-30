// gcc -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined tests/camera-logic-test.c CameraLogic.c Pattern.c -lm -o /tmp/t && /tmp/t
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../CameraLogic.h"
#include "../CameraAbi.h"
#include "../Pattern.h"

static int failures;
#define CHECK(what) do { if (!(what)) { printf("FAILED line %d: %s\n", __LINE__, #what); failures++; } } while (0)

static uint32_t pixel(const uint8_t *data, uint32_t row, uint32_t x, uint32_t y) {
  const uint8_t *p = data + y * row + x / 4 * 5;
  return (uint32_t)p[x % 4] << 2 | (p[4] >> 2 * (x % 4) & 3);
}

// 噪点：同一个种子每次相同，每帧不同；平均值不变，大小符合要求；不越界，也不碰一行末尾的空余字节
static void check_noise(void) {
  enum { width = 960, height = 720, row = 1216 };
  static struct pattern_noise n, again;
  noise_setup(&n, 64, NOISE_READ, NOISE_LIGHT, 870);
  noise_setup(&again, 64, NOISE_READ, NOISE_LIGHT, 870);
  CHECK(!memcmp(&n, &again, sizeof(n)));
  noise_setup(&again, 64, NOISE_READ, NOISE_LIGHT, 871);
  CHECK(memcmp(n.sample, again.sample, sizeof(n.sample)) && !memcmp(n.strength, again.strength, sizeof(n.strength)));
  const struct pattern_format f = {width, height, row, CAMERA_GRBG, 64};
  uint8_t *a = malloc(row * height), *b = malloc(row * height);
  for (uint32_t level = 0; level < 1024; level += 93) {                // 整个画面是同一个值，看加上噪点之后的平均和方差
    for (uint32_t y = 0; y < height; y++)
      for (uint32_t x = 0; x < row; x++)
        a[y * row + x] = x >= width / 4 * 5 ? 0xee : x % 5 < 4 ? (uint8_t)(level >> 2) : (uint8_t)((level & 3) * 0x55);
    memcpy(b, a, row * height);
    noise_add(&n, &f, 7, a);
    noise_add(&n, &f, 7, b);
    CHECK(!memcmp(a, b, row * height));
    noise_add(&n, &f, 8, b);
    CHECK(memcmp(a, b, row * height));
    double sum = 0, squares = 0;
    int spare = 0;
    for (uint32_t y = 0; y < height; y++) {
      for (uint32_t x = width / 4 * 5; x < row; x++) spare += a[y * row + x] != 0xee;
      for (uint32_t x = 0; x < width; x++) {
        const double v = pixel(a, row, x, y);
        sum += v;
        squares += v * v;
      }
    }
    CHECK(!spare);
    const double mean = sum / (width * height), variance = squares / (width * height) - mean * mean;
    const double wanted = NOISE_READ + NOISE_LIGHT * (double)(level > 64 ? level - 64 : 0), room = 4 * sqrt(wanted);
    if (level > room && level + room < 1023) {                         // 两端会被截掉一部分，不能这样比
      CHECK(fabs(mean - level) < 0.5);
      CHECK(variance > wanted * 0.97 && variance < wanted * 1.03);
    }
  }
  // 彩条加上噪点：相邻同色像素平均相差 1.128 倍标准差，所以 detail 会从几乎为 0 变得很大
  pattern_draw(&f, 3, 110, a);
  const struct raw_summary clean = raw_look(a, width, height, row);
  noise_add(&n, &f, 3, a);
  const struct raw_summary noisy = raw_look(a, width, height, row);
  printf("noise: detail %u before, %u after, means %u %u and %u %u\n", clean.detail, noisy.detail, clean.mean[0], clean.mean[1], noisy.mean[0], noisy.mean[1]);
  CHECK(clean.detail < 40 && noisy.detail > 400 && noisy.detail < 900);
  free(a);
  free(b);
}

int main(void) {
  uint32_t w[CCI_WORDS] = {0};
  // 从机 0x2d，寄存器 0x0136 写 0x13：1 字节命令，后面依次是地址高、低和数据
  CHECK(cci_write(0x2d, 0x0136, 0x13, 1, w) == 3 && w[0] == 0x2d1 && w[1] == 0x13360139 && w[2] == 0x108);
  CHECK(cci_write(0x10, 0x6f12, 0xabcd, 2, w) == 4 && w[0] == 0x101 && w[1] == 0xab126f49 && w[2] == 0xcd && w[3] == 0x108);
  CHECK(cci_write(0x2d, 0x0000, 0, 0, w) == 3 && w[1] == 0x00000029 && w[2] == 0x108);
  CHECK(cci_read(0x2d, 2, w) == 2 && w[1] == 0x2a);
  CHECK(cci_value(0x00ab485a, 2) == 0x48ab && cci_value(0x00ab485a, 1) == 0x48);
  // 与 Linux 的 F(频率, 来源, 分频) 算出的数值对照
  CHECK(source_config(0, 2) == 0x001 && source_config(3, 2) == 0x301 && source_config(2, 32) == 0x21f && source_config(2, 4) == 0x203 && source_config(2, 15) == 0x20e);
  const uint8_t levels[] = {0, 0, 16, 0, 48, 0, 64, 0, 128, 0, 192, 0, 0, 1, 0, 0, 0, 0};
  CHECK(level_index(levels, sizeof(levels), 128) == 4 && level_index(levels, sizeof(levels), 100) == 4 && level_index(levels, sizeof(levels), 192) == 5);
  CHECK(level_index(levels, sizeof(levels), 256) == 6 && level_index(levels, sizeof(levels), 257) == -1 && level_index(levels, 0, 1) == -1);
  // 0x243092b1 是平板上 MM0 的实际数值：平均 4290，峰值 4785
  CHECK(bus_vote_add(0x243092b1, 1u << 30 | 1u << 29 | 10 << 14 | 20) == (1u << 30 | 1u << 29 | 4300u << 14 | 4805));
  CHECK(bus_vote_add(0, 1u << 30 | 1u << 29 | 10 << 14 | 20) == (1u << 30 | 1u << 29 | 10u << 14 | 20));
  CHECK(bus_vote_add(1u << 29 | 0x3fffu << 14 | 0x3fff, 1u << 14 | 1) == 0x6fffffff);
  CHECK(bus_vote_again(0x243092b1) == 0x643092b1 && bus_vote_again(0) == 1u << 30);
  CHECK(csid_receiver(4, 3) == 0x332103 && csid_receiver(2, 2) == 0x232101);
  CHECK(csid_stream(CSI_RAW10) == 0x002bf007);
  struct frame_queue q = {0, 1};
  CHECK(frame_done(&q) == 0 && q.writing == 1 && q.next == -1);
  q.next = 3;
  CHECK(frame_done(&q) == 1 && q.writing == 3);
  CHECK(exposure_limit(0, 2530, 6) == 1 && exposure_limit(9000, 2530, 6) == 2524 && exposure_limit(100, 2530, 6) == 100);

  enum { width = 1296, height = 972, plain = width / 4 * 5, padded = (plain + 15) / 16 * 16 };
  CHECK(plain == 1620 && padded == 1632);
  uint8_t *data = malloc(padded * height);
  for (int pad = 0; pad < 2; pad++) {
    const uint32_t row = pad ? padded : plain;
    memset(data, 0xee, padded * height);
    const struct pattern_format format = {width, height, row, CAMERA_GRBG, 64};
    pattern_draw(&format, 3, 256, data);
    CHECK(received_row(data, width, height, 0xee) == row);
    const struct raw_summary s = raw_look(data, width, height, row);
    printf("row %u: means %u %u %u %u, %u to %u\n", row, s.mean[0], s.mean[1], s.mean[2], s.mean[3], s.low, s.high);
    CHECK(s.low >= 32 && s.high <= 1023 && s.high > 400);
    CHECK(abs(s.mean[0] - s.mean[3]) < 30);                    // 两个绿色位置应当接近
  }
  for (int sharp = 0; sharp < 2; sharp++) {                    // 全部是 512；然后每组后两个像素改成 576，同色的左右两个就相差 64
    const uint8_t group[5] = {0x80, 0x80, sharp ? 0x90 : 0x80, sharp ? 0x90 : 0x80, 0};
    for (uint32_t at = 0; at < plain * height; at++) data[at] = group[at % 5];
    const struct raw_summary s = raw_look(data, width, height, plain);
    CHECK(s.detail == (sharp ? 640 : 0) && s.mean[0] == (sharp ? 544 : 512));
  }
  free(data);
  check_noise();
  puts(failures ? "FAILED" : "all checks passed");
  return failures != 0;
}
