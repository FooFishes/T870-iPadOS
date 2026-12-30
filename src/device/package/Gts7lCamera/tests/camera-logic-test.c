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

// 开关相机三次，第一次撤回失败，硬件保留旧值。最后要回到开始前的值，也不能多加一份
static void check_shares(void) {
  const uint32_t start[] = {0x60004002, 0x243092b1, 0, 0x60000000 | 0x3ff0u << 14 | 0x3ff0}, ours = 0x60000000 | 32u << 14 | 64;
  for (unsigned i = 0; i < sizeof(start) / sizeof(*start); i++)
    for (unsigned lost = 0; lost < 8; lost++) {                        // 第 lost 位：第几次撤回没有写进去
      uint32_t hardware = start[i], command;
      struct bus_share s = {0};
      const uint32_t opened = bus_vote_add(start[i], ours);
      for (unsigned round = 0; round < 3; round++) {
        if (!s.added) hardware = bus_share_add(&s, hardware, ours);
        CHECK(bus_vote_same(hardware, opened));
        if (bus_share_remove(&s, hardware, &command)) { if (!(lost >> round & 1)) { hardware = command; s.added = false; } } else s.added = false;
        CHECK(s.added == (lost >> round & 1));
      }
      if (s.added && bus_share_remove(&s, hardware, &command)) hardware = command;
      CHECK(start[i] ? bus_vote_same(hardware, start[i]) : bus_vote_same(hardware, 0));
    }
  // 加的时候没有得到确认，而硬件其实没有收到：撤回时不能从屏幕的份额里减
  struct bus_share s = {0};
  uint32_t command = 0;
  bus_share_add(&s, 0x243092b1, ours);
  CHECK(s.added && !bus_share_remove(&s, 0x243092b1, &command) && !command);
}

// 每 1 毫秒看一次。前两帧各隔 33 毫秒，第三帧隔 gap 毫秒；之后一直正常，或者 broken：重启都不成功
static void check_recovery(void) {
  enum { ms = 1000000 };
  const uint64_t period = 33333333;
  const uint32_t gaps[] = {33, 40, 53, 54, 80, 166, 167, 170, 999, 1000, 1001, 1002, 1020, 1100, 60000};
  for (unsigned i = 0; i < sizeof(gaps) / sizeof(*gaps); i++) {
    struct recovery r = {0};
    recovery_started(&r, 0, true);
    uint64_t next = 33;
    uint32_t restarts = 0, delivered = 0, frames = 0;
    bool fresh = true;                                                 // 重启之后还没有收到过画面
    for (uint64_t t = 1; t < 5000; t++) {
      const bool done = t == next;
      if (done) next += ++frames == 2 ? gaps[i] : 33;
      const enum recovery_step step = recovery_look(&r, t * ms, done, period);
      CHECK(done ? step != RECOVERY_WAIT : step == RECOVERY_WAIT || step == RECOVERY_RESTART);
      if (step == RECOVERY_RESTART) { restarts++; fresh = true; recovery_started(&r, t * ms, true); next = t + 60; }
      else if (done) { CHECK((step == RECOVERY_SKIP) == fresh); fresh = false; }
      delivered += step == RECOVERY_DELIVER;
    }
    CHECK(restarts == (gaps[i] > 53) && delivered > 100);
  }
  // 重启一直失败：限次，间隔不长，然后放弃
  struct recovery r = {0};
  recovery_started(&r, 0, true);
  uint32_t tries = 0;
  uint64_t over = 0;
  for (uint64_t t = 1; t < 10000 && !over; t++) {
    const enum recovery_step step = recovery_look(&r, t * ms, false, period);
    if (step == RECOVERY_RESTART) { tries++; recovery_started(&r, t * ms, false); }
    if (step == RECOVERY_GIVE_UP) over = t;
  }
  CHECK(tries == RECOVERY_TRIES && over > 1000 && over < 2000);
  // 每次重启后只好一小会儿：也不能没完没了
  r = (struct recovery){0};
  recovery_started(&r, 0, true);
  tries = 0;
  bool stopped = false;
  for (uint64_t frame = 1; frame < 1000 && !stopped; frame++) {
    const enum recovery_step step = recovery_look(&r, frame * period + (frame % 10 ? 0 : period), true, period);
    if (step == RECOVERY_RESTART) { tries++; recovery_started(&r, frame * period, true); }
    stopped = step == RECOVERY_GIVE_UP;
  }
  CHECK(stopped && tries == RECOVERY_TRIES);
  // 帧率降到一半是正常的，period 会跟着变
  r = (struct recovery){0};
  recovery_started(&r, 0, true);
  recovery_look(&r, period, true, period);
  CHECK(recovery_look(&r, 3 * period, true, 2 * period) == RECOVERY_DELIVER);
}

// 固件对每个编号的态度：第 0 到 3 位是四组编号。登记过的留在表里，再登记就算冲突
struct firmware { unsigned allowed; bool taken[4][2]; unsigned writes; };
static bool place(void *context, uint16_t stream, uint16_t mask, int attempts) {
  struct firmware *f = context;
  const unsigned group = (stream & 1) * 2 + (stream >> 6 & 1), upper = stream >> 10 & 1;
  CHECK(attempts > 0 && group < 4);
  if (f->taken[group][upper] || (mask && f->taken[group][!upper]) || !(f->allowed >> group & 1)) return false;
  f->taken[group][upper] = true;
  if (mask) f->taken[group][!upper] = true;
  f->writes++;
  return true;
}
static void check_claims(void) {
  for (unsigned first = 0; first < 16; first++)
    for (unsigned second = 0; second < 16; second++) {
      struct stream_claim c[] = {{0x800, true, false, false}, {0x840, true, false, false}, {0x801, false, false, false}, {0x841, false, false, false}};
      struct firmware f = {.allowed = first};
      CHECK(claim_streams(c, 4, 0x400, place, &f) == ((first & 3) == 3));
      f.allowed = second;
      CHECK(claim_streams(c, 4, 0x400, place, &f) == (((first | second) & 3) == 3));
      f.allowed = 15;
      CHECK(claim_streams(c, 4, 0x400, place, &f) && f.writes == 4);
      CHECK(claim_streams(c, 4, 0x400, place, &f) && f.writes == 4);
    }
}

int main(void) {
  check_shares();
  check_recovery();
  check_claims();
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
