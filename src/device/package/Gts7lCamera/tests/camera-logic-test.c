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

// 一次写入的结局：写进去了；没有写进去；写进去了，却没有收到应答；没有写进去，也不知道
enum fate { WRITTEN, LOST, WRITTEN_SILENTLY, LOST_SILENTLY };
static const uint32_t valid = 1u << 29, share = 1u << 30 | 1u << 29 | 32u << 14 | 64;
struct bus { uint32_t value; struct bus_share s; };
static enum share_step change(struct bus *b, bool on, bool read, enum fate fate) {
  uint32_t command = 0;
  const enum share_step step = on ? bus_share_add(&b->s, read, b->value, share, &command) : bus_share_remove(&b->s, read, b->value, &command);
  if (step != SHARE_WRITE) return step;
  if (fate == WRITTEN || fate == WRITTEN_SILENTLY) b->value = command & ~(1u << 30);
  // 写完再读一次能分清前两种。连读都没有应答时是后两种
  loan_tried(&b->s.loan, on, fate == WRITTEN);
  if (fate == LOST) CHECK(loan_settle(&b->s.loan, true, b->value));
  return step;
}
// 开关相机三次，每次写入都有四种结局。任何时候最多有一份；读得到时，打开后恰好有一份，关闭后和开始前一样
static void check_shares(void) {
  const uint32_t start[] = {0x60004002, 0x243092b1, 0, valid | 0x3ff0u << 14 | 0x3ff0};
  for (unsigned i = 0; i < sizeof(start) / sizeof(*start); i++)
    for (unsigned fates = 0; fates < 4096; fates++) {
      struct bus b = {start[i] & ~(1u << 30), {{0}, 0}};
      const uint32_t none = b.value, one = bus_vote_add(none, share) & ~(1u << 30);
      for (unsigned step = 0; step < 6; step++) {
        const enum share_step answer = change(&b, !(step & 1), true, fates >> 2 * step & 3);
        CHECK(answer != SHARE_STUCK && (b.value == none || b.value == one));
        CHECK(change(&b, true, false, WRITTEN) == SHARE_STUCK);              // 读不到时什么也不写，也不能说带宽够了
      }
      CHECK(change(&b, true, true, WRITTEN) != SHARE_STUCK && b.value == one);
      CHECK(change(&b, true, true, WRITTEN) == SHARE_DONE && b.value == one);
      CHECK(change(&b, false, true, WRITTEN) != SHARE_STUCK && b.value == none);
      CHECK(change(&b, false, true, WRITTEN) == SHARE_DONE && b.value == none);
    }
  // 份额借着的时候，票变成了别的：说明不了里面有没有我们的。关闭时原样留着，不从来源不明的总量里减。再打开时，够用就不加，
  // 哪一项比以前的总数少才补哪一项，关闭时只减去这次补的
  const uint32_t later[] = {0, 0x20008003, 0x20100050, valid | 31u << 14 | 200, valid | 40u << 14 | 63, 33u << 14 | 66, valid | 0x3fffu << 14 | 0x3fff};
  for (unsigned i = 0; i < sizeof(start) / sizeof(*start); i++)
    for (unsigned j = 0; j < sizeof(later) / sizeof(*later); j++)
      for (unsigned fates = 0; fates < 64; fates++) {
        struct bus b = {start[i] & ~(1u << 30), {{0}, 0}};
        change(&b, true, true, fates >> 4);                                  // 借的时候就可能没有得到确认
        CHECK(change(&b, true, false, WRITTEN) == SHARE_STUCK);
        if (later[j] == b.s.loan.with || later[j] == b.s.loan.without) continue;       // 正好是我们留下的或者原来的，就不算变成了别的
        struct bus closed = b;
        b.value = closed.value = later[j];
        if (b.s.loan.state == LOAN_NONE) continue;                           // 第一次就没有写进去，手上什么也没有
        CHECK(change(&closed, false, true, WRITTEN) == SHARE_LEFT && closed.value == later[j]);
        CHECK(change(&closed, false, true, WRITTEN) == SHARE_LEFT && closed.value == later[j]);
        const uint32_t had = later[j] & valid ? later[j] : 0, with = b.s.loan.with, half = 0x3fffu << 14, low = 0x3fff;
        const uint32_t ours = ((had & half) < (with & half) || !had ? share & half : 0) | ((had & low) < (with & low) || !had ? share & low : 0);
        const uint32_t one = ours ? bus_vote_add(later[j], ours) & ~(1u << 30) : later[j];
        const enum share_step step = change(&b, true, true, fates & 3);
        CHECK(step == (ours ? SHARE_WRITE : SHARE_ENOUGH) && (b.value == later[j] || b.value == one));
        CHECK(change(&b, true, true, WRITTEN) != SHARE_STUCK && b.value == one);
        change(&b, false, true, fates >> 2 & 3);
        change(&b, false, true, WRITTEN);
        CHECK((b.value & (valid - 1)) == (had & (valid - 1)) && (ours || b.value == later[j]));
        CHECK(change(&closed, true, true, WRITTEN) == step && closed.value == one);                   // 关闭时留下过，也一样
      }
  // 撤回其实写进去了，只是没有收到应答。再打开时要补上，不能当成还在
  struct bus b = {0x20004002, {{0}, 0}};
  change(&b, true, true, WRITTEN);
  CHECK(b.value == (valid | 33u << 14 | 66));                                // 平均 1 + 32，峰值 2 + 64
  change(&b, false, true, WRITTEN_SILENTLY);
  CHECK(b.s.loan.state == LOAN_UNKNOWN && change(&b, true, true, WRITTEN) == SHARE_WRITE && b.value == (valid | 33u << 14 | 66));
  // 变了又变回来：接着用原来的记录
  b.value += 5u << 14 | 7;
  CHECK(change(&b, false, true, WRITTEN) == SHARE_LEFT && b.value == (valid | 38u << 14 | 73));
  b.value -= 5u << 14 | 7;
  CHECK(change(&b, false, true, WRITTEN) == SHARE_WRITE && b.value == 0x20004002);

  // 审查里的模拟：每次打开之后，别人又加上 0x4001。以前十次以后积了十份。现在只有第一次的一份留着，别人的一点也没有少
  b = (struct bus){0x20008003, {{0}, 0}};
  for (int i = 0; i < 10; i++) {
    CHECK(change(&b, true, true, WRITTEN) == (i ? SHARE_ENOUGH : SHARE_WRITE));
    b.value += 0x4001;
    CHECK(change(&b, false, true, WRITTEN) == SHARE_LEFT);
  }
  CHECK(b.value == (valid | (12u + 32) << 14 | (13 + 64)));
  // 反过来每次减一点，或者只减平均，也不会越积越多
  for (uint32_t less = 0x4000; less <= 0x4001; less++) {
    b = (struct bus){valid | 3000u << 14 | 3000, {{0}, 0}};
    for (int i = 0; i < 1000; i++) { change(&b, true, true, WRITTEN); b.value -= less; change(&b, false, true, WRITTEN); }
    CHECK((b.value >> 14 & 0x3fff) <= 3000 + 2 * 32 && (b.value & 0x3fff) <= 3000 + 2 * 64);
  }
  // 别人任意地加减，或者重新算过、把我们的漏掉。票里的总比他们要的多，多出来的不超过第一次的总数再加一份
  for (int run = 0; run < 2000; run++) {
    uint32_t average = 2000 + (uint32_t)rand() % 50, peak = 2000 + (uint32_t)rand() % 50;
    const uint32_t most = average + 2 * 32, highest = peak + 2 * 64;
    b = (struct bus){valid | average << 14 | peak, {{0}, 0}};
    for (int i = 0; i < 60; i++) {
      change(&b, true, rand() % 8, (enum fate)(rand() % 4));
      if (rand() % 2) {
        const uint32_t more = (uint32_t)rand() % 40, less = (uint32_t)rand() % 40, before = b.value;
        const uint32_t nowAverage = average + more - less, nowPeak = peak + less - more;
        uint32_t next = valid | nowAverage << 14 | nowPeak;
        if (rand() % 4) next = b.value + ((nowAverage - average) << 14) + nowPeak - peak;               // 加减；否则重新算过
        if (next == b.s.loan.with || next == b.s.loan.without) next = before;                             // 碰巧一样时分辨不了
        else average = nowAverage, peak = nowPeak;
        b.value = next;
      }
      change(&b, false, rand() % 8, (enum fate)(rand() % 4));
      const uint32_t a = b.value >> 14 & 0x3fff, p = b.value & 0x3fff;
      CHECK(a >= average && p >= peak && (a <= average || a - average <= most) && (p <= peak || p - peak <= highest));
    }
  }

  // 供电档位用同一份记录：升高没有得到确认，读回来已经升了，要当成借到的，之后才会还
  struct loan l = {0};
  CHECK(loan_settle(&l, false, 0) && l.state == LOAN_NONE);
  loan_try(&l, true, 3, 5);
  loan_tried(&l, true, false);
  CHECK(!loan_settle(&l, false, 5) && !loan_settle(&l, true, 4) && loan_settle(&l, true, 5) && l.state == LOAN_HELD && l.without == 3);
  loan_try(&l, false, 5, 3);
  loan_tried(&l, false, false);
  struct loan other = l;
  CHECK(loan_settle(&l, true, 3) && l.state == LOAN_NONE && loan_settle(&other, true, 5) && other.state == LOAN_HELD && other.without == 3);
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
      // 硬件里的一项不见了：合在一起的两半都要重新登记，别的不动
      const unsigned lost = first & 3, half = second & 1;
      const bool whole = second & 2;
      claim_lost(c, 4, 0x400, (uint16_t)((lost >> 1) | (lost & 1) << 6 | 0x800 | (whole ? 0 : half * 0x400)), whole ? 0x400 : 0);
      for (unsigned i = 0; i < 4; i++) CHECK(c[i].lower == !(i == lost && (whole || !half)) && c[i].upper == !(i == lost && (whole || half)));
      f.taken[lost][whole ? 0 : half] = f.taken[lost][whole ? 1 : half] = false;
      const bool again = claim_streams(c, 4, 0x400, place, &f);
      CHECK(again && (lost > 1 ? f.writes <= 5 : f.writes == 5));
    }
}

// 登记表里的一项，和每次打开时的取舍
static void check_mapping(void) {
  // 某个编号会走到哪里：看整张表，不是只看自己写的那一项
  {
    enum { ours = 12, valid = 1u << 31, either = 0x400u << 16 };
    const struct stream_claim c[] = {{0x800, true, true, true}, {0x840, true, true, true}, {0x801, false, false, false}};
    uint32_t match[6] = {valid | either | 0x800, valid | either | 0x840, 0, 0, 0, 0}, target[6] = {ours, ours, 0, 0, 0, 0};
    uint16_t bad = 1;
    CHECK(stream_look(match, target, 6, 0x800, ours) == STREAM_OURS && stream_look(match, target, 6, 0xc40, ours) == STREAM_OURS && stream_look(match, target, 6, 0x801, ours) == STREAM_NONE);
    CHECK(streams_ours(match, target, 6, c, 3, 0x400, ours, false, &bad) && !bad);
    // 回滚不完整：0x800 和 0xc00 各匹配两项，不管多出来的一项指向哪里
    match[4] = valid | either | 0x800;
    for (target[4] = 0; target[4] <= ours; target[4] += ours) {
      CHECK(stream_look(match, target, 6, 0x800, ours) == STREAM_TWICE && stream_look(match, target, 6, 0xc00, ours) == STREAM_TWICE && stream_look(match, target, 6, 0x840, ours) == STREAM_OURS);
      CHECK(!streams_ours(match, target, 6, c, 3, 0x400, ours, false, &bad) && bad == 0x800 && !streams_ours(match, target, 6, c, 3, 0x400, ours, true, &bad));
    }
    // 别人加的一项只匹配 0x800，另一半和另一个编号不受影响
    match[4] = valid | 0x800; target[4] = 3;
    CHECK(stream_look(match, target, 6, 0x800, ours) == STREAM_TWICE && stream_look(match, target, 6, 0xc00, ours) == STREAM_OURS);
    match[4] = valid | 0xc40;
    CHECK(!streams_ours(match, target, 6, c, 3, 0x400, ours, false, &bad) && bad == 0xc40);
    match[4] &= ~valid;                                          // 没有启用的一项不算
    CHECK(streams_ours(match, target, 6, c, 3, 0x400, ours, false, &bad));
    // 不需要的编号被别人用着，不妨碍
    match[4] = valid | 0x801;
    CHECK(streams_ours(match, target, 6, c, 3, 0x400, ours, false, &bad) && stream_look(match, target, 6, 0x801, ours) == STREAM_ELSEWHERE);
    match[4] = 0;
    // 只有一项，但不经映射、出错，或者用别的表
    for (unsigned kind = 0; kind < 4; kind++) {
      target[1] = kind << 16 | (kind ? ours : 3);
      CHECK(stream_look(match, target, 6, 0x840, ours) == STREAM_ELSEWHERE && !streams_ours(match, target, 6, c, 3, 0x400, ours, true, &bad) && bad == 0x840);
    }
    // 还缺的：登记之前可以，开始写之前不行
    match[1] = 0;
    CHECK(streams_ours(match, target, 6, c, 3, 0x400, ours, true, &bad) && !streams_ours(match, target, 6, c, 3, 0x400, ours, false, &bad) && bad == 0x840);
  }
  const uint32_t match = 1u << 31 | 0x400u << 16 | 0x800, target = 5;
  CHECK(entry_look(match, target, match, target) == ENTRY_OURS && entry_look(match, target | 0x3f00ff00, match, target) == ENTRY_OURS);
  CHECK(entry_look(match, 6, match, target) == ENTRY_AWAY && entry_look(match, target | 1u << 16, match, target) == ENTRY_AWAY && entry_look(match, target | 2u << 16, match, target) == ENTRY_AWAY);
  CHECK(entry_look(0, target, match, target) == ENTRY_GONE && entry_look(match & ~(1u << 31), 6, match, target) == ENTRY_GONE && entry_look(match + 1, target, match, target) == ENTRY_GONE);
  for (unsigned table = 0; table < 2; table++) for (unsigned complete = 0; complete < 2; complete++) for (unsigned placed = 0; placed < 5; placed++)
    for (unsigned away = 0; away <= placed; away++) for (unsigned failures = 0; failures < 5; failures++) {
      const struct mapping m = {table, complete, placed, away, failures};
      const enum mapping_step step = mapping_decide(&m);
      CHECK((step == MAPPING_READY) == (table && complete && !away));        // 只有全部核对无误才直接用
      CHECK(step != MAPPING_PLACE || (table && !away));
      CHECK((step == MAPPING_PROGRAM) == (!table && !placed && failures < 3));        // 失败过几次不影响已经启用的表
    }
}

int main(void) {
  check_shares();
  check_mapping();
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
  // 每秒 30、15、24、25、29.97、20 帧；太高和太低的都收在范围里
  CHECK(frame_lines_for(2530, 30000) == 2530 && frame_lines_for(2530, 15000) == 5060 && frame_lines_for(2530, 24000) == 3163 && frame_lines_for(2530, 25000) == 3036);
  CHECK(frame_lines_for(2530, 29970) == 2533 && frame_lines_for(2530, 20000) == 3795 && frame_lines_for(2530, 60000) == 2530 && frame_lines_for(2530, 1000) == 5060);
  CHECK(frame_lines_for(2530, 0) == 2530 && frame_lines_for(40000, 1) == 0xffff);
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
