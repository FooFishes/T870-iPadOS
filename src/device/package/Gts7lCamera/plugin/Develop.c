#include "Develop.h"

// 显示曲线：BT.709 的形状，按 10 位线性值查表。用牛顿迭代求 0.45 次方，不依赖数学库
static double root(double x) {
  // x^0.45 = (x^9)^(1/20)
  double p = x * x * x; p = p * p * p;
  double r = 1;
  for (int i = 0; i < 400; i++) {
    double q = r * r; q = q * q * r; q = q * q; q = q * q;   // r^20
    const double next = r - (r - p * r / q) / 20;
    if (next == r) break;
    r = next;
  }
  return r;
}

uint32_t develop_scratch(uint32_t width) { return 3 * (width + 2) * sizeof(uint16_t); }

void develop_setup(struct develop *d, const struct camera_stream *s, uint16_t *scratch) {
  *d = (struct develop){s->width, s->height, s->row_bytes, s->bayer, s->black_level, s->width > DEVELOP_FULL, {0}, scratch};
  for (int i = 0; i < 1024; i++) {
    const double x = i / 1023.0, y = x < 0.018 ? 4.5 * x : 1.099 * root(x) - 0.099;
    d->curve[i] = (uint8_t)(y * 255 + 0.5);
  }
}

// 展开一行：去掉黑电平，乘上这一行两种颜色的增益，上限 1023。两端各多一个同色的像素，供平滑使用
static void unpack(const struct develop *d, const uint8_t *raw, uint32_t y, struct develop_gains g, uint16_t *restrict out) {
  const uint8_t *restrict in = raw + (uint64_t)y * d->row_bytes;
  const uint32_t swap = d->bayer & 1, blueLine = (y ^ d->bayer >> 1) & 1, black = d->black_level;
  uint32_t gain[2] = {blueLine ? g.green : g.red, blueLine ? g.blue : g.green};
  if (swap) { const uint32_t t = gain[0]; gain[0] = gain[1]; gain[1] = t; }
  // 去掉黑电平后最大只有 1023 - black，补回来，否则最亮的地方到不了白色
  for (int i = 0; i < 2; i++) gain[i] = gain[i] * 1023 / (1023 - black);
  uint16_t *restrict to = out + 1;
  for (uint32_t i = 0; i < d->width / 4; i++) {
    const uint32_t low = in[5 * i + 4];
    for (uint32_t k = 0; k < 4; k++) {
      uint32_t v = (uint32_t)in[5 * i + k] << 2 | (low >> 2 * k & 3);
      v = v > black ? v - black : 0;
      v = v * gain[k & 1] >> 8;
      to[4 * i + k] = (uint16_t)(v > 1023 ? 1023 : v);
    }
  }
  out[0] = out[2];
  out[d->width + 1] = out[d->width - 1];
}

static uint8_t clamp(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
static uint8_t chroma_u(int r, int g, int b) { return clamp(((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128); }
static uint8_t chroma_v(int r, int g, int b) { return clamp(((128 * r - 107 * g - 21 * b + 128) >> 8) + 128); }

struct totals { uint64_t red, green, blue, bright, cells; };
static void count(struct totals *t, uint32_t r, uint32_t g, uint32_t b) {
  t->red += r; t->green += g; t->blue += b; t->cells++;
  if (g > 980 || r > 980 || b > 980) t->bright++;
}
static void summarize(const struct totals *t, struct develop_stats *stats) {
  if (!stats || !t->cells) return;
  *stats = (struct develop_stats){(uint32_t)(t->red / t->cells), (uint32_t)(t->green / t->cells), (uint32_t)(t->blue / t->cells),
                                  (uint32_t)((t->red + 2 * t->green + t->blue) / (4 * t->cells)), (uint32_t)(t->bright * 1000 / t->cells)};
}

static void develop_half(const struct develop *d, const uint8_t *raw, struct develop_gains gains, uint8_t *luma, uint32_t luma_row,
                         uint8_t *chroma, uint32_t chroma_row, struct develop_stats *stats) {
  const uint32_t w = d->width / 2, h = d->height / 2, span = d->width + 2, swap = d->bayer & 1, flip = d->bayer >> 1 & 1;
  uint16_t *top = d->lines, *bottom = d->lines + span;
  struct totals t = {0};
  for (uint32_t y = 0; y < h; y++) {
    unpack(d, raw, 2 * y, gains, top);
    unpack(d, raw, 2 * y + 1, gains, bottom);
    const uint16_t *restrict red = (flip ? bottom : top) + 1 + swap, *restrict blue = (flip ? top : bottom) + 1 + (swap ^ 1);
    const uint16_t *restrict green1 = (flip ? bottom : top) + 1 + (swap ^ 1), *restrict green2 = (flip ? top : bottom) + 1 + swap;
    uint8_t *restrict out = luma + (uint64_t)y * luma_row;
    for (uint32_t x = 0; x < w; x++) out[x] = d->curve[((uint32_t)red[2 * x] + green1[2 * x] + green2[2 * x] + blue[2 * x]) >> 2];
    if (y & 1) continue;
    // 色度的横向取相邻两个像素的平均，纵向每两行取一行
    uint8_t *restrict uv = chroma + (uint64_t)(y / 2) * chroma_row;
    for (uint32_t x = 0; x + 1 < w; x += 2) {
      const uint32_t r10 = ((uint32_t)red[2 * x] + red[2 * x + 2]) >> 1, b10 = ((uint32_t)blue[2 * x] + blue[2 * x + 2]) >> 1;
      const uint32_t g10 = ((uint32_t)green1[2 * x] + green2[2 * x] + green1[2 * x + 2] + green2[2 * x + 2]) >> 2;
      const int r = d->curve[r10], g = d->curve[g10], b = d->curve[b10];
      uv[x] = chroma_u(r, g, b);
      uv[x + 1] = chroma_v(r, g, b);
      if (!(y & 14) && !(x & 14)) count(&t, r10, g10, b10);
    }
  }
  summarize(&t, stats);
}

void develop_nv12(const struct develop *d, const uint8_t *raw, struct develop_gains gains, uint8_t *luma, uint32_t luma_row,
                  uint8_t *chroma, uint32_t chroma_row, struct develop_stats *stats) {
  if (d->shrink) { develop_half(d, raw, gains, luma, luma_row, chroma, chroma_row, stats); return; }
  const uint32_t w = d->width, span = w + 2;
  uint16_t *line[3] = {d->lines, d->lines + span, d->lines + 2 * span};   // 上一行、这一行、下一行
  struct totals t = {0};
  unpack(d, raw, 1, gains, line[0]);        // 第 0 行上面补第 1 行，颜色的次序才对
  unpack(d, raw, 0, gains, line[1]);
  for (uint32_t y = 0; y < d->height; y++) {
    unpack(d, raw, y + 1 < d->height ? y + 1 : y - 1, gains, line[2]);
    const uint16_t *restrict a = line[0], *restrict b = line[1], *restrict c = line[2];
    uint8_t *restrict out = luma + (uint64_t)y * luma_row;
    for (uint32_t x = 0; x < w; x++) {
      const uint32_t v = (uint32_t)a[x] + 2u * a[x + 1] + a[x + 2] + 2u * (b[x] + 2u * b[x + 1] + b[x + 2]) + c[x] + 2u * c[x + 1] + c[x + 2];
      out[x] = d->curve[v >> 4];
    }
    if (!(y & 1)) {
      // 这一行和下一行组成的 2×2。红在 (swap, flip)，蓝在对角
      const uint32_t swap = d->bayer & 1, flip = d->bayer >> 1 & 1;
      const uint16_t *restrict redRow = (flip ? c : b) + 1 + swap, *restrict blueRow = (flip ? b : c) + 1 + (swap ^ 1);
      const uint16_t *restrict green1 = (flip ? c : b) + 1 + (swap ^ 1), *restrict green2 = (flip ? b : c) + 1 + swap;
      uint8_t *restrict uv = chroma + (uint64_t)(y / 2) * chroma_row;
      const int sample = stats && !(y & 14);
      for (uint32_t x = 0; x < w; x += 2) {
        const uint32_t r10 = redRow[x], g10 = ((uint32_t)green1[x] + green2[x]) >> 1, b10 = blueRow[x];
        const int r = d->curve[r10], g = d->curve[g10], bl = d->curve[b10];
        uv[x] = chroma_u(r, g, bl);
        uv[x + 1] = chroma_v(r, g, bl);
        if (sample && !(x & 14)) count(&t, r10, g10, b10);
      }
    }
    uint16_t *first = line[0]; line[0] = line[1]; line[1] = line[2]; line[2] = first;
  }
  summarize(&t, stats);
}

// 双线性取一个点。位置的低 16 位是小数
static inline uint32_t blend(uint32_t a, uint32_t b, uint32_t f) { return a * (256 - f) + b * f; }

void scale_picture(const struct picture *from, struct region crop, const struct picture *to, unsigned flags) {
  const int full = (flags & SCALE_FULL_RANGE) != 0, colour = (flags & SCALE_BGRA) != 0;
  const uint32_t stepX = (crop.width << 16) / to->width, stepY = (crop.height << 16) / to->height;
  const uint32_t lastX = crop.width - 1, lastY = crop.height - 1;
  const int plain = stepX == 0x10000 && stepY == 0x10000;
  for (uint32_t y = 0; y < to->height; y++) {
    // 取像素中心对齐的位置
    const uint32_t py = plain ? y << 16 : y * stepY + stepY / 2 > 0x8000 ? y * stepY + stepY / 2 - 0x8000 : 0;
    const uint32_t y0 = py >> 16 < lastY ? py >> 16 : lastY, y1 = y0 < lastY ? y0 + 1 : y0, fy = py >> 8 & 255;
    const uint8_t *restrict a = from->luma + (uint64_t)(crop.y + y0) * from->luma_row + crop.x;
    const uint8_t *restrict b = from->luma + (uint64_t)(crop.y + y1) * from->luma_row + crop.x;
    const uint8_t *restrict uv = from->chroma + (uint64_t)((crop.y + y0) / 2) * from->chroma_row + crop.x;
    uint8_t *restrict out = to->luma + (uint64_t)y * to->luma_row;
    for (uint32_t x = 0; x < to->width; x++) {
      uint32_t luma, x0;
      if (plain) { luma = a[x]; x0 = x; }
      else {
        const uint32_t px = x * stepX + stepX / 2 > 0x8000 ? x * stepX + stepX / 2 - 0x8000 : 0, fx = px >> 8 & 255;
        x0 = px >> 16 < lastX ? px >> 16 : lastX;
        const uint32_t x1 = x0 < lastX ? x0 + 1 : x0;
        luma = (blend(a[x0], a[x1], fx) * (256 - fy) + blend(b[x0], b[x1], fx) * fy + 0x8000) >> 16;
      }
      if (!colour) { out[x] = (uint8_t)(full ? luma : 16 + (luma * 219 + 127) / 255); continue; }
      const int u = uv[x0 & ~1u] - 128, v = uv[(x0 & ~1u) + 1] - 128, l = (int)luma;
      out[4 * x] = clamp(l + ((454 * u + 128) >> 8));
      out[4 * x + 1] = clamp(l - ((88 * u + 183 * v + 128) >> 8));
      out[4 * x + 2] = clamp(l + ((359 * v + 128) >> 8));
      out[4 * x + 3] = 255;
    }
    if (colour || y & 1) continue;
    uint8_t *restrict pair = to->chroma + (uint64_t)(y / 2) * to->chroma_row;
    for (uint32_t x = 0; x + 1 < to->width; x += 2) {
      const uint32_t x0 = plain ? x : (uint32_t)((uint64_t)x * stepX >> 16) & ~1u;
      const int u = uv[x0], v = uv[x0 + 1];
      pair[x] = (uint8_t)(full ? u : 128 + ((u - 128) * 224) / 255);
      pair[x + 1] = (uint8_t)(full ? v : 128 + ((v - 128) * 224) / 255);
    }
  }
}
