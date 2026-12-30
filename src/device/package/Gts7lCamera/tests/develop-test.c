// 在电脑上测试画面转换和自动曝光。编译：gcc -O2 -fsanitize=address,undefined develop-test.c ../Pattern.c ../plugin/Develop.c ../plugin/Exposure.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../Pattern.h"
#include "../plugin/Develop.h"
#include "../plugin/Exposure.h"

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

static struct camera_stream stream(uint32_t w, uint32_t h, uint32_t bayer) {
  struct camera_stream s = {.width = w, .height = h, .row_bytes = (w / 4 * 5 + 15) & ~15u, .bayer = bayer, .black_level = 64,
                            .frame_lines = 1206, .exposure_min = 4, .exposure_max = 1200, .gain_max = 512};
  s.buffer_bytes = s.row_bytes * h;
  return s;
}
static struct pattern_format format(const struct camera_stream *s) { return (struct pattern_format){s->width, s->height, s->row_bytes, s->bayer, s->black_level}; }

struct image { uint8_t *luma, *chroma; struct picture p; };
static struct image image(uint32_t w, uint32_t h) {
  struct image i = {malloc(w * h), malloc(w * (h / 2)), {0}};
  i.p = (struct picture){i.luma, i.chroma, w, h, w, w};
  return i;
}
static void drop(struct image *i) { free(i->luma); free(i->chroma); }

// NV12 的一个点变回 RGB
static void rgb(const struct picture *p, uint32_t x, uint32_t y, int out[3]) {
  const int l = p->luma[y * p->luma_row + x], u = p->chroma[y / 2 * p->chroma_row + (x & ~1u)] - 128, v = p->chroma[y / 2 * p->chroma_row + (x | 1u)] - 128;
  out[0] = (int)(l + 1.402 * v); out[1] = (int)(l - 0.344 * u - 0.714 * v); out[2] = (int)(l + 1.772 * u);
  for (int i = 0; i < 3; i++) out[i] = out[i] < 0 ? 0 : out[i] > 255 ? 255 : out[i];
}

// 四种排列都要得到同样的颜色，否则红蓝会对调
static void colours(void) {
  for (uint32_t bayer = 0; bayer < 4; bayer++) {
    const struct camera_stream s = stream(640, 480, bayer);
    const struct pattern_format f = format(&s);
    uint8_t *raw = malloc(s.buffer_bytes);
    struct develop d;
    uint16_t *scratch = malloc(develop_scratch(s.width));
    struct image i = image(s.width, s.height);
    struct develop_stats stats;
    pattern_draw(&f, 0, 256, raw);
    develop_setup(&d, &s, scratch);
    develop_nv12(&d, raw, (struct develop_gains){256, 256, 256}, i.luma, s.width, i.chroma, s.width, &stats);
    for (uint32_t bar = 0; bar < PATTERN_BARS; bar++) {
      int c[3];
      rgb(&i.p, bar * 80 + 40, 40, c);
      for (int k = 0; k < 3; k++) {
        const int wanted = d.curve[pattern_colours[bar][k] * 1023 / 1000];
        // 亮度的权重是 1/4 1/2 1/4，不是标准的 0.30 0.59 0.11，纯色会有些偏差
        CHECK(abs(c[k] - wanted) < 48, "bayer %u bar %u channel %d: %d, wanted %d", bayer, bar, k, c[k], wanted);
      }
    }
    int grey[3];
    rgb(&i.p, 40, 40, grey);
    CHECK(abs(grey[0] - grey[1]) < 4 && abs(grey[1] - grey[2]) < 4, "grey %d %d %d", grey[0], grey[1], grey[2]);
    CHECK(i.luma[470 * 640 + 4] < 8 && i.luma[470 * 640 + 630] > 245, "ramp %u %u", i.luma[470 * 640 + 4], i.luma[470 * 640 + 630]);
    uint32_t x, y, side;
    pattern_square(&f, 0, &x, &y, &side);
    CHECK(i.luma[(y + side / 2) * 640 + x + side / 2] > 250, "square");
    CHECK(stats.green > 200 && stats.green < 700, "stats green %u", stats.green);
    free(raw); free(scratch); drop(&i);
  }
}

// 减半的画面与完整画面缩小一半应当接近，四种排列都一样
static void halves(void) {
  for (uint32_t bayer = 0; bayer < 4; bayer++) {
    const struct camera_stream s = stream(2560, 1440, bayer);
    const struct pattern_format f = format(&s);
    uint8_t *raw = malloc(s.buffer_bytes);
    uint16_t *scratch = malloc(develop_scratch(s.width));
    struct image half = image(1280, 720), full = image(2560, 1440), small = image(1280, 720);
    struct develop d;
    struct develop_stats a, b;
    pattern_draw(&f, 5, 256, raw);
    develop_setup(&d, &s, scratch);
    CHECK(d.shrink == 1, "a wide picture is reduced");
    develop_nv12(&d, raw, (struct develop_gains){300, 256, 400}, half.luma, 1280, half.chroma, 1280, &a);
    d.shrink = 0;
    develop_nv12(&d, raw, (struct develop_gains){300, 256, 400}, full.luma, 2560, full.chroma, 2560, &b);
    scale_picture(&full.p, (struct region){0, 0, 2560, 1440}, &small.p, SCALE_FULL_RANGE);
    uint32_t far = 0, off = 0;
    for (uint32_t i = 0; i < 1280 * 720; i++) far += abs(half.luma[i] - small.luma[i]) > 12;
    for (uint32_t i = 0; i < 1280 * 360; i++) off += abs(half.chroma[i] - small.chroma[i]) > 12;
    CHECK(far < 1280 * 720 / 50 && off < 1280 * 360 / 50, "bayer %u: %u luma and %u chroma values differ", bayer, far, off);   // 只允许边缘处不同
    CHECK(abs((int)a.green - (int)b.green) < 12 && abs((int)a.red - (int)b.red) < 12 && abs((int)a.blue - (int)b.blue) < 12, "statistics differ");
    free(raw); free(scratch); drop(&half); drop(&full); drop(&small);
  }
}

static void curve(void) {
  struct develop d;
  const struct camera_stream s = stream(64, 64, 0);
  develop_setup(&d, &s, NULL);
  CHECK(d.curve[0] == 0 && d.curve[1023] == 255, "ends %u %u", d.curve[0], d.curve[1023]);
  CHECK(abs(d.curve[184] - 104) <= 2, "18%% grey %u", d.curve[184]);     // BT.709：1.099 * 0.18^0.45 - 0.099 = 0.409
  for (int i = 1; i < 1024; i++) CHECK(d.curve[i] >= d.curve[i - 1], "curve falls at %d", i);
}

static void scaling(void) {
  const uint32_t sizes[][2] = {{640, 480}, {320, 240}, {1280, 960}, {352, 288}, {192, 144}, {1100, 620}};
  struct image from = image(640, 480);
  for (uint32_t y = 0; y < 480; y++) for (uint32_t x = 0; x < 640; x++) from.luma[y * 640 + x] = (uint8_t)(x * 255 / 639);
  for (uint32_t i = 0; i < 640 * 240; i++) from.chroma[i] = i & 1 ? 200 : 90;
  for (size_t n = 0; n < sizeof(sizes) / sizeof(*sizes); n++) for (unsigned flags = 0; flags < 4; flags++) {
    const uint32_t w = sizes[n][0], h = sizes[n][1];
    struct image to = {malloc(w * h * 4), malloc(w * (h / 2)), {0}};
    to.p = (struct picture){to.luma, to.chroma, w, h, flags & SCALE_BGRA ? 4 * w : w, w};
    scale_picture(&from.p, (struct region){0, 0, 640, 480}, &to.p, flags);
    if (flags == SCALE_FULL_RANGE) {
      for (uint32_t x = 0; x < w; x++) CHECK(abs(to.luma[(h / 2) * w + x] - (int)(x * 255 / (w - 1))) <= 2, "%ux%u at %u: %u", w, h, x, to.luma[(h / 2) * w + x]);
      CHECK(to.chroma[0] == 90 && to.chroma[w * (h / 2) - 1] == 200, "chroma");
    }
    if (!flags) CHECK(to.luma[0] == 16 && to.luma[w - 1] >= 234 && to.luma[w - 1] <= 235, "video range %u %u", to.luma[0], to.luma[w - 1]);
    if (flags & SCALE_BGRA) CHECK(to.luma[3] == 255 && to.luma[2] > to.luma[0], "bgra");
    // 只取右半边
    scale_picture(&from.p, (struct region){320, 0, 320, 480}, &to.p, SCALE_FULL_RANGE);
    if (!(flags & SCALE_BGRA)) CHECK(abs(to.luma[0] - 127) <= 2 && to.luma[w - 1] >= 253, "crop %u %u", to.luma[0], to.luma[w - 1]);
    free(to.luma); free(to.chroma);
  }
  drop(&from);
}

// 传感器的模型：亮度与行数乘增益成正比，场景偏红。看它多少帧收敛、会不会来回摆
static void exposing(void) {
  const struct { double scene; const char *name; } scenes[] = {{0.0004, "night"}, {0.0015, "dark"}, {0.003, "dim"}, {0.01, "room"}, {1.0, "daylight"}, {30.0, "sun"}};
  for (size_t n = 0; n < sizeof(scenes) / sizeof(*scenes); n++) {
    const struct camera_stream s = stream(640, 480, 0);
    struct exposure e;
    exposure_setup(&e, &s);
    exposure_slowest(&e, 15000);
    uint32_t history[4][2];
    for (int i = 0; i < 4; i++) { history[i][0] = e.lines; history[i][1] = e.gain; }
    int last = 0;
    struct develop_stats st = {0};
    for (int frame = 0; frame < 200; frame++) {
      const double light = scenes[n].scene * history[2][0] * history[2][1] / 32;   // 设置两帧之后才生效
      const struct develop_gains k = exposure_gains(&e);
      const double r = light * 1.4 * k.red / 256, g = light * k.green / 256, b = light * 0.6 * k.blue / 256;
      st = (struct develop_stats){(uint32_t)(r > 959 ? 959 : r), (uint32_t)(g > 959 ? 959 : g), (uint32_t)(b > 959 ? 959 : b), 0, g > 959 ? 1000 : 0};
      st.luma = (st.red + 2 * st.green + st.blue) / 4;
      if (exposure_update(&e, &st)) last = frame;
      memmove(history[1], history[0], 3 * sizeof(history[0]));
      history[0][0] = e.lines; history[0][1] = e.gain;
    }
    const int limited = (e.lines == e.longest && e.gain == s.gain_max && e.digital == 1024) || (e.lines == s.exposure_min && e.gain == 32);
    printf("%-9s settles after %3d frames: %u lines, gain %u/32, digital %u/256, luma %u, balance %u %u\n", scenes[n].name, last, e.lines, e.gain, e.digital, st.luma, e.balance.red, e.balance.blue);
    CHECK(last < 120, "%s still moving at frame %d", scenes[n].name, last);
    CHECK(limited || (st.luma > 140 && st.luma < 200), "%s luma %u", scenes[n].name, st.luma);
    if (st.luma > 140 && st.luma < 200) CHECK(abs((int)st.red - (int)st.green) < 12 && abs((int)st.blue - (int)st.green) < 12, "%s balance %u %u %u", scenes[n].name, st.red, st.green, st.blue);
  }
}

static double seconds(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void cost(void) {
  const struct camera_stream s = stream(1920, 1080, 1);
  const struct pattern_format f = format(&s);
  uint8_t *raw = malloc(s.buffer_bytes), *bgra = malloc(1920 * 1080 * 4);
  uint16_t *scratch = malloc(develop_scratch(s.width));
  struct image i = image(1920, 1080), half = image(1280, 720);
  struct develop d;
  struct develop_stats st;
  develop_setup(&d, &s, scratch);
  double t[4] = {seconds()};
  for (int n = 0; n < 20; n++) pattern_draw(&f, (uint32_t)n, 256, raw);
  t[1] = seconds();
  for (int n = 0; n < 20; n++) develop_nv12(&d, raw, (struct develop_gains){300, 256, 400}, i.luma, 1920, i.chroma, 1920, &st);
  t[2] = seconds();
  for (int n = 0; n < 20; n++) scale_picture(&i.p, (struct region){0, 0, 1920, 1080}, &half.p, SCALE_FULL_RANGE);
  t[3] = seconds();
  const struct picture out = {bgra, NULL, 1920, 1080, 7680, 0};
  for (int n = 0; n < 20; n++) scale_picture(&i.p, (struct region){0, 0, 1920, 1080}, &out, SCALE_FULL_RANGE | SCALE_BGRA);
  printf("1920x1080, ms per frame on this computer: pattern %.2f, NV12 %.2f, to 1280x720 %.2f, to BGRA %.2f\n", (t[1] - t[0]) * 50, (t[2] - t[1]) * 50,
         (t[3] - t[2]) * 50, (seconds() - t[3]) * 50);
  {
    const struct camera_stream large = stream(3264, 2448, 1);
    const struct pattern_format lf = format(&large);
    uint8_t *lr = malloc(large.buffer_bytes);
    uint16_t *ls = malloc(develop_scratch(large.width));
    struct image li = image(1632, 1224);
    struct develop ld;
    pattern_draw(&lf, 0, 256, lr);
    develop_setup(&ld, &large, ls);
    const double began = seconds();
    for (int n = 0; n < 20; n++) develop_nv12(&ld, lr, (struct develop_gains){300, 256, 400}, li.luma, 1632, li.chroma, 1632, &st);
    printf("3264x2448 reduced to 1632x1224, ms per frame: %.2f\n", (seconds() - began) * 50);
    free(lr); free(ls); drop(&li);
  }
  if (getenv("PICTURE")) {     // 存成图片供人查看
    FILE *o = fopen(getenv("PICTURE"), "wb");
    fprintf(o, "P6 1920 1080 255\n");
    for (uint32_t k = 0; k < 1920 * 1080; k++) { fputc(bgra[4 * k + 2], o); fputc(bgra[4 * k + 1], o); fputc(bgra[4 * k], o); }
    fclose(o);
  }
  free(raw); free(bgra); free(scratch); drop(&i); drop(&half);
}

// 暗处先允许 15 帧，再要求 30 帧，而亮度一直正好：曝光也要马上缩短，减少的部分由增益补上
static void hurrying(void) {
  const uint32_t frames[] = {2530, 2034, 1206}, gains[] = {32, 100, 256, 512};
  for (size_t n = 0; n < sizeof(frames) / sizeof(*frames); n++) for (size_t g = 0; g < sizeof(gains) / sizeof(*gains); g++) {
    struct camera_stream s = stream(640, 480, 0);
    s.sensor = 1;
    s.frame_lines = frames[n];
    s.exposure_max = frames[n] - 5;
    struct exposure e;
    exposure_setup(&e, &s);
    exposure_slowest(&e, 15000);
    e.lines = e.longest;
    e.gain = gains[g];
    e.wait = 3;                                    // 上一次调整还没有生效
    const uint64_t total = (uint64_t)e.lines * e.gain * e.digital;
    const struct develop_stats right = {.red = 170, .green = 170, .blue = 170, .luma = EXPOSURE_TARGET};
    CHECK(!exposure_update(&e, &right) && e.lines > s.exposure_max, "15 frames are allowed");
    exposure_slowest(&e, 30000);
    CHECK(exposure_update(&e, &right) && e.lines <= s.exposure_max && !e.settled, "still %u lines of %u", e.lines, s.exposure_max);
    const uint64_t now = (uint64_t)e.lines * e.gain * e.digital;
    CHECK(now > total - total / 50 && now < total + total / 50, "%llu became %llu", (unsigned long long)total, (unsigned long long)now);
    for (int i = 0; i < 40; i++) exposure_update(&e, &right);
    CHECK(e.settled && e.balanced && e.lines <= s.exposure_max, "does not settle");
  }
}

int main(void) {
  curve(); colours(); halves(); scaling(); exposing(); hurrying(); cost();
  printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
  return failures != 0;
}
