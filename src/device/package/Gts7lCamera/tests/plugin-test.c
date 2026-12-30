// 插件的采集、照片、通知、编码器和录像统计，接在真的内核服务和合成彩条上，用真的线程。
// 对应用重要的是：每次按下快门恰好有一个结果；停止和重新开始不会互相等待；过期的断流通知不发；帧率是要的那个
#include "fakes/system.h"
#include "../plugin/Encoder.h"
#include "../plugin/Link.h"
#include "../plugin/Movie.h"
#include "../plugin/Notify.h"
#include "../plugin/Stream.h"
#include "../plugin/Values.h"
char *strstr(const char *, const char *);
int sscanf(const char *, const char *, ...);

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAILED line %d: %s ", __LINE__, #c); printf(__VA_ARGS__); printf("\n"); } } while (0)
typedef void (^handler)(CVPixelBufferRef, CMTime);

static unsigned frames, stills;
static uint64_t last_at;
static CMBaseObjectRef stream, stop_inside, restart_inside;
static int slow_inside;                                      // 这一张里耽搁一会儿
static int late_inside;                                      // 2：这一张里按快门；1：下一张里耽搁到过了期限
static void restart(void), press(void);
static unsigned get(unsigned *n) { return __atomic_load_n(n, __ATOMIC_ACQUIRE); }
static OSStatus start(void) { return ((const FigCaptureStreamClass *)CMBaseObjectGetVTable(stream)->derived)->start(stream); }
static void set(const char *key, CFTypeRef value) {
  extern CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char *, uint32_t);
  CFStringRef k = CFStringCreateWithCString(NULL, key, 0);
  CHECK(!CMBaseObjectGetVTable(stream)->base->set(stream, k, value), "%s", key);
  CFRelease(k);
  if (value) CFRelease(value);
}
static uint64_t ms(void) { return mach_absolute_time() / 1000000; }
#define WAIT(c, limit) do { const uint64_t until = ms() + (limit); while (!(c) && ms() < until) nap(2); } while (0)

static void press(void) { set("StillImageCaptureNow", dictionary()); }
static CFTypeRef one(CFStringRef key, CFTypeRef value) { CFMutableDictionaryRef d = dictionary(); put(d, key, value); return d; }
static CFTypeRef output(int width, int height) {
  CFMutableDictionaryRef d = dictionary();
  put(d, CFSTR("Width"), number(width));
  put(d, CFSTR("Height"), number(height));
  put(d, CFSTR("PixelFormat"), number('420f'));
  return d;
}

static void prepare(void) {
  handler video = ^(CVPixelBufferRef picture, CMTime at) {
    (void)picture;
    __atomic_store_n(&last_at, (uint64_t)at.value, __ATOMIC_RELEASE);
    __atomic_fetch_add(&frames, 1, __ATOMIC_ACQ_REL);
    if (__atomic_exchange_n(&slow_inside, 0, __ATOMIC_ACQ_REL)) nap(300);
    CMBaseObjectRef mine = __atomic_exchange_n(&stop_inside, NULL, __ATOMIC_ACQ_REL);
    if (mine) stream_stop(mine);
    if (__atomic_exchange_n(&restart_inside, NULL, __ATOMIC_ACQ_REL)) restart();
    const int late = __atomic_load_n(&late_inside, __ATOMIC_ACQUIRE);
    if (late) __atomic_store_n(&late_inside, late - 1, __ATOMIC_RELEASE);
    if (late == 2) press();
    if (late == 1) nap(2300);
  };
  handler still = ^(CVPixelBufferRef picture, CMTime at) { (void)picture; (void)at; __atomic_fetch_add(&stills, 1, __ATOMIC_ACQ_REL); };
  CFMutableDictionaryRef outputs = dictionary(), handlers = dictionary(), enabled = dictionary();
  put(outputs, CFSTR("PrimaryScaler"), output(320, 240));
  put(outputs, CFSTR("StillImage"), output(640, 480));
  CFMutableDictionaryRef a = dictionary(), b = dictionary();
  CFDictionarySetValue(a, CFSTR("PixelBufferHandler"), (CFTypeRef)video);
  CFDictionarySetValue(b, CFSTR("PixelBufferHandler"), (CFTypeRef)still);
  put(handlers, CFSTR("PrimaryScaler"), a);
  put(handlers, CFSTR("StillImage"), b);
  CFDictionarySetValue(enabled, CFSTR("PrimaryScaler"), kCFBooleanTrue);
  set("VideoOutputConfigurations", outputs);
  set("VideoOutputHandlers", handlers);
  set("VideoOutputsEnabled", enabled);
}
static void more_frames(unsigned n) { const unsigned now = get(&frames); WAIT(get(&frames) >= now + n, 5000); CHECK(get(&frames) >= now + n, "no pictures"); }

static void photos(void) {
  // 相机关着时按下：马上知道失败
  press();
  WAIT(notices("photo") == 1, 1000);
  CHECK(notices("photo") == 1 && !get(&stills), "");
  CHECK(!start(), "");
  more_frames(5);
  for (int i = 0; i < 4; i++) press();                       // 连拍：一张不多，一张不少
  WAIT(get(&stills) == 4, 2000);
  more_frames(5);
  CHECK(get(&stills) == 4 && notices("photo") == 1, "%u %u", get(&stills), notices("photo"));

  // 一直没有缓冲区：每次从自己按下时算起，两秒之后失败
  __atomic_store_n(&pool_fails, true, __ATOMIC_RELEASE);
  uint64_t pressed[3];
  for (int i = 0; i < 3; i++) { pressed[i] = ms(); press(); nap(300); }
  for (unsigned i = 0; i < 3; i++) {
    WAIT(notices("photo") >= 2 + i, 4000);
    const uint64_t took = ms() - pressed[i];
    CHECK(took >= 1990 && took < 2300, "photo %u failed after %u ms", i, (uint32_t)took);
  }
  for (int i = 0; i < 10; i++) press();                      // 排满时，多出来的马上失败；停止时，还在等的都失败
  WAIT(notices("photo") >= 6, 500);
  CHECK(notices("photo") == 6, "%u", notices("photo"));
  stream_stop(stream);
  WAIT(notices("photo") >= 14, 500);
  __atomic_store_n(&pool_fails, false, __ATOMIC_RELEASE);
  nap(50);
  CHECK(notices("photo") == 14 && get(&stills) == 4, "%u %u", notices("photo"), get(&stills));
}

// 快门在期限之内进了这一张画面，但是交付之前耽搁了很久：已经过期，只能算失败
static void late(void) {
  const unsigned given = get(&stills), failed = notices("photo");
  CHECK(!start(), "");
  more_frames(3);
  __atomic_store_n(&late_inside, 2, __ATOMIC_RELEASE);
  WAIT(get(&stills) + notices("photo") > given + failed, 5000);
  nap(100);
  CHECK(get(&stills) == given && notices("photo") == failed + 1, "%u delivered, %u failed", get(&stills) - given, notices("photo") - failed);
  press();                                                   // 之后的不受影响
  WAIT(get(&stills) > given, 1000);
  CHECK(get(&stills) == given + 1 && notices("photo") == failed + 1, "");
  stream_stop(stream);
}

// 在交出画面的线程上停止、重新开始，等新的一次已经交出十张才返回。旧的那次的结论里只能有自己的数
static void restart(void) { stream_stop(stream); CHECK(!start(), ""); more_frames(10); }
static void conclusion(unsigned number, unsigned spare) {
  char line[400] = "", mark[] = "sent ";
  unsigned converted = 0, sent = 0;
  WAIT(logged("frames read") >= number, 1000);
  CHECK(logged("frames read") == number && last_line("frames read", line, sizeof(line)), "");
  const char *a = strstr(line, "read, "), *b = strstr(line, mark);
  CHECK(a && b && sscanf(a, "read, %u converted", &converted) == 1 && sscanf(b, "sent %u", &sent) == 1, "%s", line);
  CHECK(converted >= 3 && sent <= converted && converted - sent <= spare, "%s", line);
}
// 同一次采集，插件和内核各记一行，编号相同。内核收到的 = 读到的 + 被盖掉的 + 停止时还没有读的
static unsigned concluded(void) { return logged("before the first frame"); }
static void adding_up(unsigned earlier, unsigned blocked, unsigned unread) {              // earlier：这次采集开始之前已经有几次的结论
  char line[400] = "", missed[400] = "", stopped[400] = "", mark[40];
  unsigned number = 0, read = 0, first = 0, later = 0, absent = 9, unclear = 9, late = 9, frames = 0, taken = 0, replaced = 0, after = 0;
  WAIT(concluded() > earlier, 5000);
  CHECK(concluded() == earlier + 1 && last_line("frames read", line, sizeof(line)) && last_line("before the first frame", missed, sizeof(missed)), "%u after %u", concluded(), earlier);
  const char *a = strstr(line, "(number "), *b = strstr(missed, "NOT read "), *c;
  CHECK(a && sscanf(a, "(number %u): %u frames read", &number, &read) == 2, "%s", line);
  CHECK(b && sscanf(b, "NOT read %u before the first frame and %u later; judged by time only: %u not received, %u unclear, %u came late", &first, &later, &absent, &unclear, &late) == 5, "%s", missed);
  snprintf(mark, sizeof(mark), "last one read, number %u", number);
  WAIT(last_line(mark, stopped, sizeof(stopped)), 5000);
  c = strstr(stopped, "after ");
  CHECK(c && sscanf(c, "after %u frames: %u read, %u replaced before they were read, %u after", &frames, &taken, &replaced, &after) == 4, "%s", stopped);
  CHECK(taken == read && replaced == first + later && frames == taken + replaced + after, "%s%s%s", line, missed, stopped);
  CHECK(later >= blocked && after >= unread, "%s%s", missed, stopped);
}
static void counting(void) {
  const unsigned before = logged("frames read");
  CHECK(!start(), "");
  more_frames(3);
  __atomic_store_n(&restart_inside, stream, __ATOMIC_RELEASE);
  conclusion(before + 1, 0);
  stream_stop(stream);
  conclusion(before + 2, 1);                                 // 最后一张转换完时可能已经要求停止，就不交了
  adding_up(before + 1, 0, 0);
  // 交出一张时耽搁了 300 毫秒：之间的画面没有读，这是编号能证明的
  CHECK(!start(), "");
  more_frames(5);
  __atomic_store_n(&slow_inside, 1, __ATOMIC_RELEASE);
  more_frames(5);
  stream_stop(stream);
  adding_up(before + 2, 2, 0);
  // 耽搁之后就停止：最后几张也没有读，但不是来不及，要分开数
  CHECK(!start(), "");
  more_frames(5);
  __atomic_store_n(&stop_inside, stream, __ATOMIC_RELEASE);
  __atomic_store_n(&slow_inside, 1, __ATOMIC_RELEASE);
  adding_up(before + 3, 0, 2);
}

static void rates(void) {
  CHECK(!start(), "");
  static const double wanted[] = {24, 25, 29.97, 15, 10, 30};
  for (int i = 0; i < 6; i++) {
    set("MaximumFrameRate", real(wanted[i]));
    more_frames(3);
    const uint64_t from = __atomic_load_n(&last_at, __ATOMIC_ACQUIRE);
    const unsigned count = get(&frames);
    nap(1500);
    const double rate = (get(&frames) - count) * 1e9 / (double)(__atomic_load_n(&last_at, __ATOMIC_ACQUIRE) - from);
    CHECK(rate > wanted[i] * 0.96 && rate < wanted[i] * 1.04, "wanted %.2f, got %.2f", wanted[i], rate);
  }
  stream_stop(stream);
}

static void losing(void) {
  CHECK(!start(), "");
  more_frames(3);
  kernel_break();
  WAIT(notices("lost") == 1, 1000);
  CHECK(notices("lost") == 1, "%u", notices("lost"));
  // 通知还没有发出，应用已经重新开始：不能再发
  CHECK(!start(), "");
  more_frames(3);
  notices_hold(true);
  kernel_break();
  WAIT(logged("LOST after") == 2, 1000);
  CHECK(!start(), "");
  more_frames(3);
  notices_hold(false);
  WAIT(logged("out of date"), 1000);
  CHECK(logged("out of date") == 1 && notices("lost") == 1, "%u %u", logged("out of date"), notices("lost"));
  more_frames(10);
  stream_stop(stream);
}

// 在交出画面的线程上停止，别人同时重新开始，又不断按快门
static void racing(void) {
  const unsigned before = get(&stills) + notices("photo");
  unsigned pressed = 0;
  for (int i = 0; i < 40; i++) {
    CHECK(!start(), "round %d", i);
    if (i % 3) more_frames(1);
    for (int j = 0; j < i % 4; j++, pressed++) press();
    if (i % 2) { __atomic_store_n(&stop_inside, stream, __ATOMIC_RELEASE); if (i % 5) WAIT(!__atomic_load_n(&stop_inside, __ATOMIC_ACQUIRE), 1000); }
    else stream_stop(stream);
  }
  __atomic_store_n(&stop_inside, NULL, __ATOMIC_RELEASE);
  stream_stop(stream);
  WAIT(get(&stills) + notices("photo") - before >= pressed, 3000);
  nap(100);
  CHECK(get(&stills) + notices("photo") - before == pressed, "%u results for %u photos", get(&stills) + notices("photo") - before, pressed);
}

// ---- 编码器 ----
static OSStatus usage_answers[2], first_answer;
static int calls;
static OSStatus inner_set(CMBaseObjectRef o, CFStringRef key, CFTypeRef value) { (void)o; (void)key; return usage_answers[integer(one(CFSTR("v"), CFRetain(value)), CFSTR("v"), 0) != 1]; }
static OSStatus inner_start(CMBaseObjectRef o, void *s, uint64_t size, CFDictionaryRef a) { (void)o; (void)s; (void)size; (void)a; return 0; }
static OSStatus inner_encode(CMBaseObjectRef o, void *f, CVPixelBufferRef p, CMTime at, CMTime d, CFDictionaryRef options, uint32_t *flags) {
  (void)o; (void)f; (void)p; (void)at; (void)d; (void)options; (void)flags;
  return calls++ ? 0 : first_answer;
}
static OSStatus inner_complete(CMBaseObjectRef o, CMTime until) { (void)o; (void)until; return 0; }
static OSStatus inner_supported(CMBaseObjectRef o, CFDictionaryRef *out) { (void)o; (void)out; return 0; }
struct functions {
  uintptr_t version;
  OSStatus (*start)(CMBaseObjectRef, void *, uint64_t, CFDictionaryRef);
  OSStatus (*encode)(CMBaseObjectRef, void *, CVPixelBufferRef, CMTime, CMTime, CFDictionaryRef, uint32_t *);
  OSStatus (*complete)(CMBaseObjectRef, CMTime);
  OSStatus (*supported)(CMBaseObjectRef, CFDictionaryRef *);
};
static OSStatus make_inner(uint32_t codec, CFAllocatorRef a, CMBaseObjectRef *out) {
  static const CMBaseClass base = {.version = 1, .storage = 8, .set = inner_set};
  static const struct functions class = {1, inner_start, inner_encode, inner_complete, inner_supported};
  static const CMBaseVTable table = {NULL, &base, &class};
  (void)codec;
  return CMDerivedObjectCreate(a, &table, 0, out);
}
void *fake_encoder(void) { return (void *)make_inner; }
static OSStatus (*create)(uint32_t, CFAllocatorRef, CMBaseObjectRef *);
OSStatus VTRegisterVideoEncoderWithInfo(uint32_t codec, CFDictionaryRef about, OSStatus (*f)(uint32_t, CFAllocatorRef, CMBaseObjectRef *)) { (void)codec; (void)about; create = f; return 0; }

static void encode(OSStatus calls_usage, OSStatus recording_usage, OSStatus first, unsigned refused, int usage) {
  CMBaseObjectRef e = NULL;
  usage_answers[0] = calls_usage; usage_answers[1] = recording_usage; first_answer = first; calls = 0;
  CHECK(!create('avc1', NULL, &e), "");
  const struct functions *f = CMBaseObjectGetVTable(e)->derived;
  CHECK(!f->start(e, NULL, 1920 | 1080ull << 32, NULL), "");
  unsigned bad = 0;
  for (int i = 0; i < 10; i++) bad += f->encode(e, NULL, NULL, (CMTime){i + (i > 4), 30, 1, 0}, (CMTime){1, 30, 1, 0}, NULL, NULL) != 0;
  f->complete(e, (CMTime){0});
  CFRelease(e);
  char line[300] = "";
  last_line("encoder: completed,", line, sizeof(line));
  char used[24];
  snprintf(used, sizeof(used), "usage %d", usage);
  CHECK(bad == refused && strstr(line, used), "%u refused, %s", bad, line);
  if (!first) CHECK(strstr(line, "judged by time only: 1 missing, 0 more at the end, 0 unclear, 0 came late"), "%s", line);
}
// 系统对同一个编码器再次开始：上一次的错误和计数都不算
static void encode_again(void) {
  CMBaseObjectRef e = NULL;
  usage_answers[0] = 0; usage_answers[1] = -12900; first_answer = -50; calls = 0;
  CHECK(!create('avc1', NULL, &e), "");
  const struct functions *f = CMBaseObjectGetVTable(e)->derived;
  for (int round = 0; round < 3; round++) {
    CHECK(!f->start(e, NULL, 1920 | 1080ull << 32, NULL), "");
    unsigned bad = 0;
    for (int i = 0; i < 10; i++) bad += f->encode(e, NULL, NULL, (CMTime){100 * round + i, 30, 1, 0}, (CMTime){1, 30, 1, 0}, NULL, NULL) != 0;
    f->complete(e, (CMTime){0});
    char line[300] = "";
    last_line("encoder: completed,", line, sizeof(line));
    CHECK(bad == (round ? 0 : 10) && strstr(line, round ? "frame 10," : "frame 1,") && strstr(line, round ? " 0 refused, 0 dropped, judged by time only: 0 missing" : " 10 refused"), "round %d: %u refused, %s", round, bad, line);
    first_answer = 0;
  }
  CFRelease(e);
}
static void encoders(void) {
  encoder_start();
  CHECK(create, "");
  if (!create) return;
  encode(0, 0, 0, 0, 1);
  encode(-12900, 0, 0, 0, 0);                                // 请求被拒绝：仍在用默认的，记录也要这么写
  encode(0, 0, -50, 1, 7);                                   // 第一帧失败，退回默认用途
  encode(0, -12900, -50, 10, 1);                             // 退回也被拒绝：后面的都不送
  encode(0, 0, 0, 0, 1);                                     // 上一次失败不影响下一次录像
  encode_again();
}

// ---- 录像统计 ----
static unsigned written;
static void plain_write(const void *self, const void *name, CMSampleBufferRef s, const void *input) { (void)self; (void)name; (void)s; (void)input; written++; }
static Boolean plain_microphone(const void *self, const void *name, const void **error) { (void)self; (void)name; (void)error; return true; }
static int plain_begin(const void *self, const void *name, const void *settings, const void *video, float rate, const CMTime *stop, const CMTime *after) {
  (void)self; (void)name; (void)settings; (void)video;
  written += rate == 30 && stop->value == 7 && after->value == 8;
  return -5;
}
static void plain_end(const void *self, const void *name, int error) { (void)self; (void)name; written += error == 3; }
struct method methods[7] = {{"BWFileCoordinatorNode", "renderSampleBuffer:forInput:", (void *)plain_write},
                            {"BWFileCoordinatorNode", "startRecordingWithSettings:videoSettings:maxFrameRate:stopAtPTS:startAfterPTS:", (void *)plain_begin},
                            {"BWFileCoordinatorNode", "stopRecordingWithErrorCode:", (void *)plain_end},
                            {"BWAudioSourceNode", "start:", (void *)plain_microphone}, {"BWAudioConverterNode", "renderSampleBuffer:forInput:", (void *)plain_write},
                            {"BWQuickTimeMovieFileSinkNode", "renderSampleBuffer:forInput:", (void *)plain_write}};
enum { COORDINATOR, BEGIN, END, MICROPHONE, CONVERTER, FILES };
static void feed(int which, const void *self, uint32_t type, CMSampleBufferRef s) {
  ((void (*)(const void *, const void *, CMSampleBufferRef, const void *))methods[which].code)(self, "renderSampleBuffer:forInput:", s, &type);
  CFRelease(s);
}
static void movies(void) {
  movie_start();
  static const int one_file, other_file;
  const void *const files[] = {&one_file, &other_file};
  const uint32_t types[] = {'vide', 'soun'};
  for (int f = 0; f < 2; f++) for (int t = 0; t < 2; t++) feed(FILES, files[f], types[t], sample(0, 0, 0, "Start", 0));
  // 两个录像交错着写：一个从 10 秒开始，声音开头垫了 48 毫秒，结尾早 20 毫秒；另一个从 100 秒开始，声音晚 200 毫秒
  for (int i = 0; i < 30; i++) {
    feed(FILES, files[0], 'vide', sample(10 + i / 30.0, 1 / 30.0, 1, NULL, 0));
    feed(FILES, files[1], 'vide', sample(100 + i / 30.0, 1 / 30.0, 1, NULL, 0));
  }
  feed(FILES, files[0], 'soun', sample(9.952, 0.5, 500, NULL, 0.048));
  feed(FILES, files[1], 'soun', sample(100.2, 0.8, 800, NULL, 0));
  feed(FILES, files[0], 'soun', sample(10.452, 0.528, 528, NULL, 0));
  for (int f = 0; f < 2; f++) for (int t = 0; t < 2; t++) feed(FILES, files[f], types[t], sample(0, 0, 0, "Stop", 0));
  CHECK(written == 71, "%u", written);
  CHECK(logged("picture until Stop: 30 buffers, 30 samples, 3000 bytes, 10.000 s to 11.000 s") == 1 && logged("30 buffers, 30 samples, 3000 bytes, 100.000 s to 101.000 s") == 1, "");
  char line[300];
  int starts = 1, ends = 1;
  unsigned seen = 0;
  last_line("the sound starts", line, sizeof(line));
  const char *at = strstr(line, "the sound starts");
  CHECK(at && sscanf(at, "the sound starts %d us after the picture and ends %d us", &starts, &ends) == 2 && starts / 100 == 2000 && ends / 100 == 0, "%s", line);
  seen = logged("the sound starts");
  CHECK(seen == 2 && logged("the sound starts 0 us after the picture and ends -20000 us after it") + logged("the sound starts 0 us after the picture and ends -19999 us after it") == 1,
        "%u pairs", seen);

  // 编码前的声音经过转换节点，它不说属于哪个文件。只有一个录像时就是它的；几个一起时只能给出合计，不能算在先停的那个头上
  static const int one_converter, other_converter;
  written = 0;
  feed(FILES, files[0], 'soun', sample(0, 0, 0, "Start", 0));
  feed(CONVERTER, &one_converter, 'soun', sample(10, 0.5, 500, NULL, 0));
  feed(FILES, files[1], 'soun', sample(0, 0, 0, "Start", 0));
  for (int i = 0; i < 3; i++) feed(CONVERTER, &one_converter, 'soun', sample(10.5 + i, 1, 1000, NULL, 0));
  for (int i = 0; i < 5; i++) feed(CONVERTER, &other_converter, 'soun', sample(100 + i, 1, 1000, NULL, 0));
  for (int f = 0; f < 2; f++) feed(FILES, files[f], 'soun', sample(100 * f, 1, 1, NULL, 0));
  feed(FILES, files[0], 'soun', sample(0, 0, 0, "Stop", 0));
  CHECK(!logged("sound before encoding until"), "the total of two recordings belongs to neither");
  CHECK(logged("sound before encoding, all recordings together, until Stop: 4 buffers, 3500 samples") == 1 &&
        logged("sound before encoding, all recordings together, until Stop: 5 buffers, 5000 samples") == 1, "");
  feed(CONVERTER, &other_converter, 'soun', sample(105, 1, 1000, NULL, 0));
  feed(FILES, files[1], 'soun', sample(0, 0, 0, "Stop", 0));
  CHECK(!logged("sound before encoding until") && logged("sound before encoding, all recordings together, until Stop: 6 buffers, 6000 samples") == 1, "");
  // 都停了之后重新算，单独的一个又是它自己的。转换节点比文件先开始也一样
  feed(CONVERTER, &one_converter, 'soun', sample(200, 1, 1000, NULL, 0));
  feed(FILES, files[0], 'soun', sample(0, 0, 0, "Start", 0));
  feed(CONVERTER, &one_converter, 'soun', sample(201, 1, 1000, NULL, 0));
  feed(FILES, files[0], 'soun', sample(200, 1, 1, NULL, 0));
  feed(FILES, files[0], 'soun', sample(0, 0, 0, "Stop", 0));
  CHECK(logged("sound before encoding until Stop: 2 buffers, 2000 samples") == 1 && logged("sound before encoding until") == 1 && written == 21, "%u", written);
}

// 只有原始声音、没有编码输出就停了：单独说明，也不能留给下一次
static void unencoded(void) {
  static const int file, converter;
  const unsigned alone = logged("sound before encoding until"), together = logged("all recordings together");
  for (int round = 0; round < 2; round++) {
    feed(FILES, &file, 'soun', sample(0, 0, 0, "Start", 0));
    for (int i = 0; i < 3 * (round + 1); i++) feed(CONVERTER, &converter, 'soun', sample(300 + i, 1, 1000, NULL, 0));
    if (round) feed(FILES, &file, 'soun', sample(300, 1, 1, NULL, 0));
    feed(FILES, &file, 'soun', sample(0, 0, 0, "Stop", 0));
    CHECK(logged("sound before encoding, nothing encoded, until Stop: 3 buffers, 3000 samples") == 1, "");
    CHECK(logged("sound before encoding until") == alone + (unsigned)round, "");
  }
  CHECK(logged("sound before encoding until Stop: 6 buffers, 6000 samples") == 1 && logged("all recordings together") == together, "");
}

// 请求、画面和声音的时间都换到系统的时钟上。会话的时钟慢 20 秒；声音的时间戳又多减了一次，就能看出它晚了 20 秒，而画面没有
static double now(void) { return (double)mach_absolute_time() / 1e9; }
static void clocks(const char *what, double *at, double *session, double *picture, double *picture_came, double *sound, double *sound_came) {
  char line[400] = "";
  last_line(what, line, sizeof(line));
  const char *a = strstr(line, " at ");
  CHECK(a && sscanf(a, " at %lf s, session clock %lf s; last picture taken at %lf s, came at %lf s; last sound taken at %lf s, came at %lf s", at, session, picture, picture_came, sound, sound_came) == 6,
        "%s: %s", what, line);
}
static bool near(double a, double b) { return a - b < 1 && b - a < 1; }              // 电脑忙时会耽搁，所以要分辨的都差几秒
static void timing(void) {
  static const int coordinator, file;
  const struct { uint32_t type; CFTypeRef clock; } microphone = {0, CFSTR("audio device")};
  int (*const begin)(const void *, const char *, const void *, const void *, float, const CMTime *, const CMTime *) = (void *)methods[BEGIN].code;
  double at, session, picture, picture_came, sound, sound_came;
  const CMTime until = {7, 1, 1, 0}, after = {8, 1, 1, 0};
  written = 0;
  // 没有麦克风：会话用的就是系统的时钟。请求照样传下去，结果也不变
  feed(COORDINATOR, &coordinator, 'vide', sample(now() - 5, 1 / 30.0, 1, NULL, 0));
  double asked = now();
  CHECK(begin(&coordinator, "start", NULL, NULL, 30, &until, &after) == -5 && written == 2, "%u", written);
  clocks("recording asked for", &at, &session, &picture, &picture_came, &sound, &sound_came);
  CHECK(near(at, asked) && near(session, asked) && near(picture, asked - 5) && near(picture_came, asked) && !sound_came, "%f %f %f %f", at - asked, session - asked, picture - asked, sound_came);

  session_behind = 20;
  CHECK(((Boolean (*)(const void *, const char *, const void **))methods[MICROPHONE].code)(&microphone, "start:", NULL), "");
  feed(COORDINATOR, &coordinator, 'vide', sample(now() - 25, 1 / 30.0, 1, NULL, 0));
  feed(COORDINATOR, &coordinator, 'vide', sample(0, 0, 0, "Start", 0));                                   // 只有命令，不算画面
  feed(COORDINATOR, &coordinator, 'soun', sample(now() - 40, 0.02, 1024, NULL, 0));
  asked = now();
  clocks("first sound", &at, &session, &picture, &picture_came, &sound, &sound_came);
  CHECK(near(at, asked) && near(session, asked - 20) && near(picture, asked - 5) && near(sound, asked - 20) && near(sound_came, asked), "%f %f %f", session - asked, picture - asked, sound - asked);
  feed(COORDINATOR, &coordinator, 'soun', sample(now() - 40, 0.02, 1024, NULL, 0));
  CHECK(logged("first sound came") == 1, "%u", logged("first sound came"));
  ((void (*)(const void *, const char *, int))methods[END].code)(&coordinator, "stop", 3);
  clocks("stop asked for (3)", &at, &session, &picture, &picture_came, &sound, &sound_came);
  CHECK(near(at, asked) && near(session, asked - 20) && near(picture, asked - 5) && near(sound, asked - 20) && near(sound_came, asked), "%f %f %f", session - asked, picture - asked, sound - asked);
  feed(FILES, &file, 'soun', sample(0, 0, 0, "Stop", 0));
  clocks("Stop reaches the sound of the file", &at, &session, &picture, &picture_came, &sound, &sound_came);
  CHECK(written == 8, "%u", written);
  session_behind = 0;
}

int main(void) {
  // 插件可能在内核核对文件之前就连上。那时记下的结果是旧的，再问一次才知道
  kernel_publish();
  CHECK(link_open() && !link_parts(false), "%x", link_parts(false));
  kernel_parts(CAMERA_PART_FORMATS | CAMERA_PART_JPEG);
  CHECK(link_open() && !link_parts(false), "%x", link_parts(false));
  CHECK(link_parts(true) == (CAMERA_PART_FORMATS | CAMERA_PART_JPEG) && link_parts(false) == (CAMERA_PART_FORMATS | CAMERA_PART_JPEG), "%x", link_parts(false));
  CHECK(!stream_create(0, &stream), "");
  prepare();
  photos();
  late();
  counting();
  rates();
  losing();
  racing();
  encoders();
  movies();
  unencoded();
  timing();
  CFRelease(stream);
  CHECK(!logged("NOT given back") && !logged("does NOT start") && !logged("map buffer"), "");
  printf("%s\n", failures ? "FAILED" : "all checks passed");
  return failures != 0;
}
