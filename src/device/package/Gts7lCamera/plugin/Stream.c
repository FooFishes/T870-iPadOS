#include "Stream.h"
#include "Develop.h"
#include "../Turns.h"
#include "Exposure.h"
#include "Flow.h"
#include "Link.h"
#include "Notify.h"
#include "Values.h"

// 系统从一个镜头可以要几路画面：两路连续的，一路照片。照片只在系统要的时候才给
#define OUTPUTS 3
#define STILL 2
static CFStringRef output_name(int i) { return i == 0 ? CFSTR("PrimaryScaler") : i == 1 ? CFSTR("SecondaryScaler") : CFSTR("StillImage"); }

typedef void (^PixelBufferHandler)(CVPixelBufferRef, CMTime);

struct output {
  CVPixelBufferPoolRef pool;
  uint32_t width, height, format;
  struct region crop;                 // 在 NATIVE_WIDTH × NATIVE_HEIGHT 里的范围
  CFTypeRef handlers;                 // {PixelBufferHandler: 块}
  bool enabled;
};

// 一次采集，从启动到停止。每次都是新的一份，所以迟到的停止和自己结束的线程都不会碰到下一次的东西
struct capture {
  CMBaseObjectRef object;
  struct stream *stream;
  pthread_t thread;
  uint32_t number;                    // 内核给的编号
  uint32_t turn;                      // 这个镜头的第几次采集，见 ../Turns.h
  bool running, ended;                // running：没有人要求停止；ended：线程不再收画面，只剩收尾
  bool orphan;                        // 在自己的线程上被要求停止，没有人能等它，由它自己释放
  struct camera_stream sensor;
  struct develop develop;
  struct exposure exposure;
  uint32_t width, height;             // 转换之后的画面
  uint32_t sent[OUTPUTS], failed[OUTPUTS];     // 每一路交出了几张，几次没有缓冲区
  uint16_t *scratch;
  uint8_t *luma, *chroma;
};

struct stream {
  pthread_mutex_t lock;               // 保护属性、输出和照片的请求
  struct values values;
  uint32_t index;
  struct output outputs[OUTPUTS];
  struct photos photos;
  pthread_mutex_t gate;               // 保护下面几项。状态改变时通知 changed，见 ../Turns.h
  pthread_cond_t changed;
  struct turns turns;
  struct capture *capture;
  pthread_t worker;                   // 采集线程，状态是 TURN_FREE 时没有意义
};

static const uint32_t formats[] = {'420f', '420v', 'BGRA'};
// 我们没有声明 DeferAdditionOfAttachments，所以 CMCapture 不调用 stream_attach，而是从画面上按这个名字取拍摄信息
#define ATTACHMENT CFSTR("MetadataDictionary")

static struct stream *storage(CMBaseObjectRef object) { return CMBaseObjectGetDerivedStorage(object); }

static CFStringRef port_type(uint32_t position, uint32_t index) {
  return position == CAMERA_FRONT ? CFSTR("PortTypeFront") : index ? CFSTR("PortTypeBackSuperWide") : CFSTR("PortTypeBack");
}

// ---- 声明 ----

static CFDictionaryRef rectangle(double x, double y, double w, double h) { return CGRectCreateDictionaryRepresentation((CGRect){x, y, w, h}); }

static CFDictionaryRef supported_output(void) {
  CFMutableDictionaryRef d = dictionary();
  CFMutableArrayRef list = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
  for (size_t i = 0; i < sizeof(formats) / sizeof(*formats); i++) {
    CFNumberRef n = number((int32_t)formats[i]);
    CFArrayAppendValue(list, n);
    CFRelease(n);
  }
  put(d, CFSTR("SupportedPixelFormats"), list);
  put(d, CFSTR("NativeWidth"), number(NATIVE_WIDTH));
  put(d, CFSTR("NativeHeight"), number(NATIVE_HEIGHT));
  put(d, CFSTR("MaxDownscaleFactor"), real(16));
  put(d, CFSTR("MaxScaleFactor"), real(4));
  put(d, CFSTR("MinScaleFactor"), real(0.0625));
  put(d, CFSTR("DefaultCropRect"), rectangle(0, 0, NATIVE_WIDTH, NATIVE_HEIGHT));
  return d;
}

static CFArrayRef supported_formats(void) {
  CFMutableArrayRef list = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
  CFMutableDictionaryRef d = dictionary(), outputs = dictionary();
  CMFormatDescriptionRef description = NULL;
  if (!CMVideoFormatDescriptionCreate(kCFAllocatorDefault, '420f', NATIVE_WIDTH, NATIVE_HEIGHT, NULL, &description)) put(d, CFSTR("FormatDescription"), description);
  put(d, CFSTR("VideoMinFrameRate"), real(1));
  put(d, CFSTR("VideoMaxFrameRate"), real(NATIVE_RATE));
  put(d, CFSTR("SensorWidth"), number(NATIVE_WIDTH));
  put(d, CFSTR("SensorHeight"), number(NATIVE_HEIGHT));
  put(d, CFSTR("SensorCropRect"), rectangle(0, 0, NATIVE_WIDTH, NATIVE_HEIGHT));
  put(d, CFSTR("ISOBase"), number(50));
  put(d, CFSTR("DefaultAEMaxGain"), real(16));
  for (int i = 0; i < OUTPUTS; i++) put(outputs, output_name(i), supported_output());
  put(d, CFSTR("SupportedOutputs"), outputs);
  CFArrayAppendValue(list, d);
  CFRelease(d);
  return list;
}

static void add_number(struct values *v, CFStringRef key, bool writable, CFTypeRef value) {
  values_add(v, key, CFSTR("Number"), writable ? CFSTR("ReadWrite") : CFSTR("ReadOnly"), value);
  CFRelease(value);
}
static void add_collection(struct values *v, CFStringRef key, bool writable, CFTypeRef value) {
  values_add(v, key, CFSTR("Collection"), writable ? CFSTR("ReadWrite") : CFSTR("ReadOnly"), value);
  if (value) CFRelease(value);
}

// 声明的画面里一个像素对应传感器上多宽，单位微米。系统用它和焦距计算视角
static double pixel_size(const struct camera_stream *c) {
  const double used = c->width * NATIVE_HEIGHT > c->height * NATIVE_WIDTH ? (double)c->height * NATIVE_WIDTH / NATIVE_HEIGHT : c->width;
  return c->pixel_nm / 1000.0 * used / NATIVE_WIDTH;
}

static void declare(struct stream *s, const struct camera_stream *camera) {
  struct values *v = &s->values;
  values_add(v, CFSTR("PortType"), CFSTR("String"), CFSTR("ReadOnly"), port_type(camera->position, s->index));
  values_add(v, CFSTR("Manufacturer"), CFSTR("String"), CFSTR("ReadOnly"), CFSTR("Samsung"));
  values_add(v, CFSTR("UniqueID"), CFSTR("String"), CFSTR("ReadOnly"), port_type(camera->position, s->index));
  values_add(v, CFSTR("LocalizedName"), CFSTR("String"), CFSTR("ReadOnly"), camera->position == CAMERA_FRONT ? CFSTR("Front Camera") : CFSTR("Back Camera"));
  add_collection(v, CFSTR("SupportedFormatsArray"), false, supported_formats());
  add_number(v, CFSTR("FormatIndex"), true, number(0));
  add_number(v, CFSTR("MinimumFrameRate"), true, real(NATIVE_RATE));
  add_number(v, CFSTR("MaximumFrameRate"), true, real(NATIVE_RATE));
  add_number(v, CFSTR("PixelSize"), false, real(pixel_size(camera)));
  add_number(v, CFSTR("FocalLength"), false, real(camera->focal_um / 1000.0));
  add_number(v, CFSTR("LensFNumber"), false, real(camera->f_number_x100 / 100.0));
  CFMutableDictionaryRef size = dictionary();
  put(size, CFSTR("width"), number(NATIVE_WIDTH));
  put(size, CFSTR("height"), number(NATIVE_HEIGHT));
  add_collection(v, CFSTR("SensorDimensions"), false, size);
  // 系统按 sensorID 在 CMCapture 的 CameraSetup.plist 里找处理参数，找不到时用默认的；没有这一项时整个查找都放弃
  CFMutableDictionaryRef module = dictionary();
  put(module, CFSTR("sensorID"), number((int32_t)camera->sensor));
  add_collection(v, CFSTR("ModuleInfo"), false, module);
  add_collection(v, CFSTR("VideoOutputConfigurations"), true, NULL);
  // 启动之前系统必定会读这一项，没有声明就启动失败。内容是各路画面的颜色标记，要与 deliver 写在画面上的一致
  CFMutableDictionaryRef colors = dictionary();
  for (int i = 0; i < OUTPUTS; i++) {
    CFMutableDictionaryRef one = dictionary();
    CFDictionarySetValue(one, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2);
    CFDictionarySetValue(one, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4);
    CFDictionarySetValue(one, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2);
    put(colors, output_name(i), one);
  }
  add_collection(v, CFSTR("VideoOutputsColorInfo"), false, colors);
  add_collection(v, CFSTR("VideoOutputHandlers"), true, NULL);
  add_collection(v, CFSTR("VideoOutputsEnabled"), true, dictionary());
  add_collection(v, CFSTR("StillImageCaptureNow"), true, NULL);
}

// ---- 属性 ----

static bool readable(uint32_t format) {
  for (size_t i = 0; i < sizeof(formats) / sizeof(*formats); i++) if (formats[i] == format) return true;
  return false;
}

static void replace(CFTypeRef *slot, CFTypeRef value) {
  if (value) CFRetain(value);
  if (*slot) CFRelease(*slot);
  *slot = value;
}

static CVPixelBufferPoolRef own_pool(uint32_t width, uint32_t height, uint32_t format) {
  CFMutableDictionaryRef want = dictionary();
  put(want, kCVPixelBufferWidthKey, number((int32_t)width));
  put(want, kCVPixelBufferHeightKey, number((int32_t)height));
  put(want, kCVPixelBufferPixelFormatTypeKey, number((int32_t)format));
  put(want, kCVPixelBufferIOSurfacePropertiesKey, dictionary());
  CVPixelBufferPoolRef pool = NULL;
  const int error = CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL, want, &pool);
  if (error) link_log("own buffer pool failed (%d)", error);
  CFRelease(want);
  return pool;
}

static uint32_t even(double v, uint32_t limit) { return v <= 0 ? 0 : v >= limit ? limit : (uint32_t)v & ~1u; }

static void configure(struct stream *s, int i, CFTypeRef value) {
  struct output *o = &s->outputs[i];
  if (!value || CFGetTypeID(value) != CFDictionaryGetTypeID()) { replace((CFTypeRef *)&o->pool, NULL); o->width = 0; return; }
  o->width = (uint32_t)integer(value, CFSTR("Width"), NATIVE_WIDTH);
  o->height = (uint32_t)integer(value, CFSTR("Height"), NATIVE_HEIGHT);
  o->format = (uint32_t)integer(value, CFSTR("PixelFormat"), '420f');
  o->crop = (struct region){0, 0, NATIVE_WIDTH, NATIVE_HEIGHT};
  CFTypeRef crop = CFDictionaryGetValue(value, CFSTR("CropRect"));
  CGRect r;
  if (crop && CFGetTypeID(crop) == CFDictionaryGetTypeID() && CGRectMakeWithDictionaryRepresentation(crop, &r) && r.width >= 2 && r.height >= 2) {
    o->crop.x = even(r.x, NATIVE_WIDTH - 2);
    o->crop.y = even(r.y, NATIVE_HEIGHT - 2);
    o->crop.width = even(r.width, NATIVE_WIDTH - o->crop.x);
    o->crop.height = even(r.height, NATIVE_HEIGHT - o->crop.y);
  }
  CFTypeRef pool = CFDictionaryGetValue(value, CFSTR("BufferPool"));
  if (pool) replace((CFTypeRef *)&o->pool, pool);
  else if (!o->format) replace((CFTypeRef *)&o->pool, NULL);     // 系统还没有定下格式
  else {
    if (o->pool) CFRelease(o->pool);
    o->pool = own_pool(o->width, o->height, o->format);
  }
  link_log("output %d: %ux%u format %08x, crop %u %u %u %u, %s pool", i, o->width, o->height, o->format, o->crop.x, o->crop.y, o->crop.width, o->crop.height,
           pool ? "client's" : o->pool ? "own" : "no");
}

static void copy_entry(const void *key, const void *value, void *into) { CFDictionarySetValue(into, key, value); }
// 系统可以只给出一路，甚至只给出其中一项（例如照片的缓冲区数量）。没有提到的保持原样，否则正在使用的预览会被关掉
static CFMutableDictionaryRef merged(const struct values *v, CFStringRef key, CFDictionaryRef change) {
  CFDictionaryRef before = CFDictionaryGetValue(v->current, key);
  CFMutableDictionaryRef all = before ? CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, before) : dictionary();
  for (int i = 0; i < OUTPUTS; i++) {
    CFTypeRef one = CFDictionaryGetValue(change, output_name(i)), old = CFDictionaryGetValue(all, output_name(i));
    if (!one) continue;
    if (!old || CFGetTypeID(one) != CFDictionaryGetTypeID() || CFGetTypeID(old) != CFDictionaryGetTypeID()) { CFDictionarySetValue(all, output_name(i), one); continue; }
    CFMutableDictionaryRef both = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, old);
    CFDictionaryApplyFunction(one, copy_entry, both);
    put(all, output_name(i), both);
  }
  return all;
}

static OSStatus stream_set(CMBaseObjectRef object, CFStringRef key, CFTypeRef value) {
  struct stream *s = storage(object);
  pthread_mutex_lock(&s->lock);
  OSStatus status = 0;
  const bool map = value && CFGetTypeID(value) == CFDictionaryGetTypeID();
  if (key && CFEqual(key, CFSTR("VideoOutputHandlers"))) {
    // 只给出要改的那几路。块存在字典里，由字典持有，这里不直接处理块的引用计数
    for (int i = 0; map && i < OUTPUTS; i++) {
      CFTypeRef one = CFDictionaryGetValue(value, output_name(i));
      if (one) replace(&s->outputs[i].handlers, CFGetTypeID(one) == CFDictionaryGetTypeID() ? one : NULL);
    }
  } else {
    // 按下快门：系统写这一项，然后等 StillImage 输出给出一帧。值里是降噪之类的选项，这里都没有
    if (key && CFEqual(key, CFSTR("StillImageCaptureNow"))) {
      uint32_t photo;
      const bool accepted = photo_wanted(&s->photos, nanoseconds(mach_absolute_time()), &photo);
      if (accepted) link_log("photo %u wanted", photo);
      else { link_error("photo %u FAILED: %s", photo, s->photos.open ? "too many are waiting" : "the camera is off"); notify(object, NOTICE_PHOTO_FAILED, photo); }
    }
    const bool configurations = key && CFEqual(key, CFSTR("VideoOutputConfigurations"));
    for (int i = 0; configurations && map && i < OUTPUTS; i++) {
      char text[420];
      CFTypeRef one = CFDictionaryGetValue(value, output_name(i));
      if (one) { text_of(one, text, sizeof(text)); link_log("wants output %d: %s", i, text); }
    }
    CFMutableDictionaryRef all = configurations && map ? merged(&s->values, key, value) : NULL;
    status = values_set(&s->values, key, all ? all : value);
    for (int i = 0; !status && configurations && i < OUTPUTS; i++)
      if (!all || CFDictionaryGetValue(value, output_name(i))) configure(s, i, all ? CFDictionaryGetValue(all, output_name(i)) : NULL);
    if (all) CFRelease(all);
    if (!status && map && CFEqual(key, CFSTR("VideoOutputsEnabled"))) {
      for (int i = 0; i < OUTPUTS; i++) {
        CFTypeRef one = CFDictionaryGetValue(value, output_name(i));
        if (one && CFGetTypeID(one) == CFBooleanGetTypeID()) s->outputs[i].enabled = CFBooleanGetValue(one);
      }
    }
  }
  pthread_mutex_unlock(&s->lock);
  return status;
}

static OSStatus stream_copy(CMBaseObjectRef object, CFStringRef key, CFAllocatorRef allocator, void *out) {
  (void)allocator;
  struct stream *s = storage(object);
  pthread_mutex_lock(&s->lock);
  const OSStatus status = values_copy(&s->values, key, out);
  pthread_mutex_unlock(&s->lock);
  return status;
}

// ---- 画面 ----

// 系统按这些数字更新界面上的曝光、写照片信息、计算视角。c 是传感器的尺寸，不是转换之后的
static CFDictionaryRef describe_frame(const struct camera_stream *c, const struct camera_frame *f, const struct exposure *e, uint32_t luma, uint32_t index, uint64_t period) {
  const struct develop_gains *g = &e->balance;
  CFMutableDictionaryRef d = dictionary();
  CFDictionarySetValue(d, CFSTR("PortType"), port_type(c->position, index));
  const double analog = f->gain / 32.0, gain = analog * e->digital / 256, seconds = (double)f->exposure * c->line_ns / 1e9, f_number = c->f_number_x100 / 100.0;
  if (!luma) luma = 1;
  put(d, CFSTR("ExposureTime"), real(seconds));
  put(d, CFSTR("AGC"), number((int32_t)(analog * 256)));
  put(d, CFSTR("sensorDGain"), number(256));
  put(d, CFSTR("ispDGain"), number((int32_t)e->digital));
  put(d, CFSTR("ISOSpeedRating"), number((int32_t)(gain * 50)));
  put(d, CFSTR("Fnumber"), real(f_number));
  put(d, CFSTR("FocalLength"), real(c->focal_um / 1000.0));
  put(d, CFSTR("PracticalFocalLength"), real(c->focal_um / 1000.0));
  put(d, CFSTR("FocalLenIn35mmFilm"), number((int32_t)(c->focal_um * 36.0 / (pixel_size(c) * NATIVE_WIDTH) + 0.5)));
  // 入射照度的常用公式 E = 250 N² / (t S)，再按这一帧偏亮还是偏暗修正。只是估计，没有校准过
  if (seconds > 0 && gain > 0) put(d, CFSTR("LuxLevel"), number((int32_t)(250 * f_number * f_number / (seconds * gain * 50) * luma / EXPOSURE_TARGET + 0.5)));
  put(d, CFSTR("AEAverage"), number((int32_t)luma));
  put(d, CFSTR("AETarget"), number(EXPOSURE_TARGET));
  put(d, CFSTR("CurrentFrameRate"), real(period ? 1e9 / (double)period : NATIVE_RATE));      // 实际收到画面的间隔
  put(d, CFSTR("SNR"), real(30));
  put(d, CFSTR("NormalizedSNR"), real(30));
  put(d, CFSTR("AWBRGain"), number((int32_t)g->red * 16));
  put(d, CFSTR("AWBGGain"), number((int32_t)g->green * 16));
  put(d, CFSTR("AWBBGain"), number((int32_t)g->blue * 16));
  put(d, CFSTR("AEStable"), number(e->settled != 0));      // 系统用 CFNumberGetValue 读，所以不是布尔值
  put(d, CFSTR("AWBStable"), number(e->balanced != 0));
  put(d, CFSTR("AFStable"), number(1));
  put(d, CFSTR("RawSensorWidth"), number(NATIVE_WIDTH));
  put(d, CFSTR("RawSensorHeight"), number(NATIVE_HEIGHT));
  return d;
}

// 声明的画面与传感器的画面之间，保持比例取最大的居中部分
static struct region sensor_region(const struct camera_stream *c, struct region r) {
  uint64_t w = c->width, h = c->height;
  if (w * NATIVE_HEIGHT > h * NATIVE_WIDTH) w = h * NATIVE_WIDTH / NATIVE_HEIGHT; else h = w * NATIVE_HEIGHT / NATIVE_WIDTH;
  const uint64_t left = (c->width - w) / 2, top = (c->height - h) / 2;
  return (struct region){(uint32_t)(left + r.x * w / NATIVE_WIDTH) & ~1u, (uint32_t)(top + r.y * h / NATIVE_HEIGHT) & ~1u,
                         (uint32_t)(r.width * w / NATIVE_WIDTH) & ~1u, (uint32_t)(r.height * h / NATIVE_HEIGHT) & ~1u};
}

static bool fill(CVPixelBufferRef buffer, const struct picture *from, struct region crop) {
  const uint32_t format = CVPixelBufferGetPixelFormatType(buffer);
  if (!readable(format) || CVPixelBufferLockBaseAddress(buffer, 0)) return false;
  struct picture to = {.width = (uint32_t)CVPixelBufferGetWidth(buffer), .height = (uint32_t)CVPixelBufferGetHeight(buffer)};
  unsigned flags = format == '420v' ? 0 : SCALE_FULL_RANGE;
  if (format == 'BGRA') {
    flags |= SCALE_BGRA;
    to.luma = CVPixelBufferGetBaseAddress(buffer);
    to.luma_row = (uint32_t)CVPixelBufferGetBytesPerRow(buffer);
  } else {
    to.luma = CVPixelBufferGetBaseAddressOfPlane(buffer, 0);
    to.luma_row = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(buffer, 0);
    to.chroma = CVPixelBufferGetBaseAddressOfPlane(buffer, 1);
    to.chroma_row = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(buffer, 1);
  }
  const bool usable = to.luma && (to.chroma || format == 'BGRA') && crop.width && crop.height;
  if (usable) scale_picture(from, crop, &to, flags);
  CVPixelBufferUnlockBaseAddress(buffer, 0);
  return usable;
}

// 返回画面是否交了出去
static bool deliver(struct capture *c, int i, const struct camera_stream *shown, const struct picture *from, CMTime when, CFDictionaryRef metadata) {
  struct stream *s = c->stream;
  struct output *o = &s->outputs[i];
  pthread_mutex_lock(&s->lock);
  PixelBufferHandler handler = o->handlers ? (PixelBufferHandler)CFDictionaryGetValue(o->handlers, CFSTR("PixelBufferHandler")) : NULL;
  if ((!o->enabled && i != STILL) || !o->pool || !o->width || !handler || (CFTypeRef)handler == kCFNull) { pthread_mutex_unlock(&s->lock); return false; }
  CFTypeRef keep = CFRetain(o->handlers);
  CVPixelBufferPoolRef pool = (CVPixelBufferPoolRef)CFRetain(o->pool);
  const struct region crop = o->crop;
  pthread_mutex_unlock(&s->lock);

  CVPixelBufferRef buffer = NULL;
  const int error = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &buffer);
  const bool good = !error && buffer && fill(buffer, from, sensor_region(shown, crop));
  if (good) {
    CVBufferSetAttachment(buffer, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, 1);
    CVBufferSetAttachment(buffer, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, 1);
    CVBufferSetAttachment(buffer, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, 1);
    CFMutableDictionaryRef own = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, metadata);
    put(own, CFSTR("TotalSensorCropRect"), rectangle(crop.x, crop.y, crop.width, crop.height));    // 每一路取的范围可以不同
    CVBufferSetAttachment(buffer, ATTACHMENT, own, 1);
    CFRelease(own);
    if (!c->sent[i]++) link_log("output %d: first frame, %zux%zu %08x", i, CVPixelBufferGetWidth(buffer), CVPixelBufferGetHeight(buffer), CVPixelBufferGetPixelFormatType(buffer));
    handler(buffer, when);
  } else if (!c->failed[i]++) link_error("output %d: no buffer (%d)", i, error);
  if (buffer) CFRelease(buffer);
  CFRelease(pool);
  CFRelease(keep);
  return good;
}

struct brightness { uint32_t mean, least, most; };
// 每 8 行、每 8 个像素取一个。没有人看屏幕时，从日志就能判断画面是不是全黑或者没有变化
static struct brightness measure(const uint8_t *luma, uint32_t width, uint32_t height) {
  struct brightness b = {0, 255, 0};
  uint64_t sum = 0;
  uint32_t count = 0;
  for (uint32_t y = 0; y < height; y += 8) {
    for (uint32_t x = 0; x < width; x += 8, count++) {
      const uint8_t v = luma[(size_t)y * width + x];
      sum += v;
      if (v < b.least) b.least = v;
      if (v > b.most) b.most = v;
    }
  }
  b.mean = count ? (uint32_t)(sum / count) : 0;
  return b;
}

// 每千秒多少帧，因为帧率可以是 29.97 这样的小数
static uint32_t rate_of(const struct values *v, CFStringRef key) {
  CFTypeRef value = CFDictionaryGetValue(v->current, key);
  double rate = NATIVE_RATE;
  if (value && CFGetTypeID(value) == CFNumberGetTypeID()) CFNumberGetValue(value, kCFNumberDoubleType, &rate);
  return rate < 1 ? 1000 : rate > 1000 ? 1000000 : (uint32_t)(rate * 1000 + 0.5);
}

static void release(struct capture *c) {
  free(c->chroma);
  free(c->luma);
  free(c->scratch);
  free(c);
}

// 在启动之前就把内存准备好，不够时启动直接失败，不会出现「已经启动却没有画面」
static struct capture *prepare(CMBaseObjectRef object, struct stream *s) {
  struct capture *c = calloc(1, sizeof(*c));
  if (!c) return NULL;
  c->object = object;
  c->stream = s;
  c->sensor = link_info()->stream[s->index];
  c->scratch = malloc(develop_scratch(c->sensor.width));
  develop_setup(&c->develop, &c->sensor, c->scratch);
  exposure_setup(&c->exposure, &c->sensor);
  c->width = c->sensor.width >> c->develop.shrink;             // 大的画面转换时减半，只为减半之后的大小申请内存
  c->height = c->sensor.height >> c->develop.shrink;
  c->luma = malloc((size_t)c->width * c->height);
  c->chroma = malloc((size_t)c->width * c->height / 2);
  if (c->scratch && c->luma && c->chroma) return c;
  release(c);
  return NULL;
}

static const char TOO_LATE[] = "no output in time";
static void photo_failed(CMBaseObjectRef object, uint32_t photo, const char *why) {
  link_error("photo %u FAILED: %s", photo, why);
  notify(object, NOTICE_PHOTO_FAILED, photo);
}

// 用这张画面完成等得最久的一个请求。每次请求最后恰好有一个结果，见 Flow.h。
// 交付时系统可能就在这个线程上来停止采集，那时排队的都算失败，而这一个已经取出来，仍由这里按是否交付来了结
static void serve_photo(struct capture *c, const struct camera_stream *shown, const struct picture *picture, CMTime when, CFDictionaryRef metadata) {
  struct stream *s = c->stream;
  struct photo taken;
  for (;;) {
    pthread_mutex_lock(&s->lock);
    const enum photo_next next = photo_take(&s->photos, &taken, nanoseconds(mach_absolute_time()));
    pthread_mutex_unlock(&s->lock);
    if (next == PHOTO_NONE) return;
    if (next == PHOTO_TAKEN) break;
    photo_failed(c->object, taken.number, TOO_LATE);
  }
  const bool given = deliver(c, STILL, shown, picture, when, metadata);
  pthread_mutex_lock(&s->lock);
  const enum photo_step step = photo_tried(&s->photos, &taken, nanoseconds(mach_absolute_time()), given);
  pthread_mutex_unlock(&s->lock);
  if (step == PHOTO_DONE) link_log("photo %u delivered", taken.number);
  else if (step == PHOTO_FAILED) photo_failed(c->object, taken.number, "no output");
  else link_log("photo %u waits, the output is not ready", taken.number);
}

// 过了期限的，或者采集已经结束时所有还在排队的，逐个报告失败
static void expire_photos(struct stream *s, CMBaseObjectRef object, const char *why) {
  for (;;) {
    uint32_t photo;
    pthread_mutex_lock(&s->lock);
    const bool over = photo_expired(&s->photos, &photo, nanoseconds(mach_absolute_time()));
    pthread_mutex_unlock(&s->lock);
    if (!over) return;
    photo_failed(object, photo, why);
  }
}
static void close_photos(struct stream *s, CMBaseObjectRef object, const char *why) {
  pthread_mutex_lock(&s->lock);
  photos_close(&s->photos);
  pthread_mutex_unlock(&s->lock);
  expire_photos(s, object, why);
}

static void show_frame(struct capture *c, uint32_t frames, const struct camera_frame *f, uint64_t spent, const struct develop_stats *stats, uint64_t period) {
  const struct brightness b = measure(c->luma, c->width, c->height);
  const struct exposure *e = &c->exposure;
  link_log("frame %u (sequence %u, %u dropped): picture mean %u, %u to %u, %llu us to develop, luma %u, bright %u, exposure %u lines gain %u x %u, balance %u %u, "
           "every %llu us, sent %u %u %u, failed %u", frames, f->sequence, f->dropped, b.mean, b.least, b.most, microseconds(spent) / frames, stats->luma, stats->bright,
           e->lines, e->gain, e->digital, e->balance.red, e->balance.blue, period / 1000, c->sent[0], c->sent[1], c->sent[STILL], c->failed[0] + c->failed[1] + c->failed[STILL]);
}

static void *run(void *context) {
  struct capture *c = context;
  struct stream *s = c->stream;
  struct camera_stream shown = c->sensor;                      // 转换之后的画面
  shown.width = c->width;
  shown.height = c->height;
  const struct picture picture = {c->luma, c->chroma, c->width, c->height, c->width, c->width};
  const uint32_t every = link_info()->log ? 30 : 300;          // 平时每 10 秒记一行
  struct exposure *e = &c->exposure;
  struct meter meter = {0};
  struct pace pace = {0};
  struct supply supply = {0};                                  // 收到的全部画面，包括按帧率跳过的
  uint64_t spent = 0, last = nanoseconds(mach_absolute_time());
  uint32_t frames = 0, seen = 0, skipped = 0, rate = RATE_MOST;                   // rate：要求传感器用的帧率
  int error = 0;
  pthread_setname_np("T870 camera");
  pthread_set_qos_class_self_np(0x21, 0);      // 与界面同级，否则预览会掉帧
  link_exposure(c->number, e->lines, e->gain, rate);
  while (__atomic_load_n(&c->running, __ATOMIC_ACQUIRE)) {
    struct camera_frame f = {0};
    error = link_wait(c->number, &f);
    const uint8_t *raw = error ? NULL : link_buffer(f.buffer);
    if (error && error != LINK_NOTHING_YET && !__atomic_load_n(&c->running, __ATOMIC_ACQUIRE)) break;      // 正常的停止
    if (feed_over(&last, nanoseconds(mach_absolute_time()), raw ? FEED_FRAME : error && error != LINK_NOTHING_YET ? FEED_BROKEN : FEED_NOTHING)) break;
    expire_photos(s, c->object, TOO_LATE);
    pthread_mutex_lock(&s->lock);
    const bool photo = s->photos.waiting;
    const uint32_t least = rate_of(&s->values, CFSTR("MinimumFrameRate")), most = rate_of(&s->values, CFSTR("MaximumFrameRate"));
    pthread_mutex_unlock(&s->lock);
    if (!raw) { link_log("no frame (%x)", error); continue; }
    const uint64_t at = nanoseconds(f.host_time);
    seen++;
    meter_add(&meter, at, f.sequence);
    supply_add(&supply, at, f.sequence, f.least_ns, f.most_ns);
    if (source_rate(most) != rate) { rate = source_rate(most); link_exposure(c->number, e->lines, e->gain, rate); }
    const bool video = pace_take(&pace, at, most);             // 系统要的帧率比传感器能用的还低时，多出来的画面不转换。照片不受影响
    skipped += !video;
    if (!video && !photo) continue;
    struct develop_stats stats = {0};
    const uint64_t began = mach_absolute_time();
    if (f.row_bytes && f.row_bytes <= c->sensor.row_bytes) c->develop.row_bytes = f.row_bytes;
    develop_nv12(&c->develop, raw, exposure_gains(e), c->luma, c->width, c->chroma, c->width, &stats);
    link_done(c->number);                                                  // 已经转换成自己的一份，缓冲区可以改写了。交付可能要很久，不能等到那之后
    spent += mach_absolute_time() - began;
    if (!__atomic_load_n(&c->running, __ATOMIC_ACQUIRE)) break;
    CFDictionaryRef metadata = describe_frame(&c->sensor, &f, e, stats.luma, s->index, meter.period);
    exposure_slowest(e, least);
    if (exposure_update(e, &stats)) link_exposure(c->number, e->lines, e->gain, rate);
    const CMTime when = CMClockMakeHostTimeFromSystemUnits(f.host_time);
    for (int i = 0; video && i < STILL && __atomic_load_n(&c->running, __ATOMIC_ACQUIRE); i++) deliver(c, i, &shown, &picture, when, metadata);
    if (photo && !c->orphan) serve_photo(c, &shown, &picture, when, metadata);
    CFRelease(metadata);
    if (++frames == 1 || frames == 30 || !(frames % every)) show_frame(c, frames, &f, spent, &stats, meter.period);
  }

  const bool alone = __atomic_load_n(&c->running, __ATOMIC_ACQUIRE);       // 没有人要求停止
  // 先公布不再收画面了，再做收尾。这时来启动的会等本线程做完，然后重新开始，不会以为它还在采集
  __atomic_store_n(&c->ended, true, __ATOMIC_RELEASE);
  link_done(c->number);
  if (!c->orphan) close_photos(s, c->object, "the camera stopped");        // 否则 collect 已经做过，现在的请求可能属于下一次采集
  if (alone) {
    // 硬件先停下来，再告诉系统。线程由下一次启动或停止来收回，见 collect
    link_stop(c->number);
    link_error("stream %u LOST after %u frames (%x)", s->index, frames, error);
    notify(c->object, NOTICE_NO_FRAMES, c->turn);
  }
  // 每次采集的结论。第一行是读到的画面后来怎样：按系统要的帧率跳过的不是出错，交付失败另列。第二行是没有读到的：前两个数由编号得出，是确定的；
  // 后面的只看时间，不能当成确定缺了。最后一次读取之后内核又收到几张，见内核里同一编号的 camera stopped
  supply_end(&supply);
  link_error("stream %u, capture %u (number %u): %u frames read, %u converted, %u skipped for the rate, sent %u %u %u, failed %u",
             s->index, c->turn, c->number, seen, frames, skipped, c->sent[0], c->sent[1], c->sent[STILL], c->failed[0] + c->failed[1] + c->failed[STILL]);
  link_error("stream %u, capture %u: NOT read %u before the first frame and %u later; judged by time only: %u not received, %u unclear, %u came late",
             s->index, c->turn, supply.first, supply.unread, supply.absent, supply.unclear, supply.uneven);
  if (c->orphan) {
    CMBaseObjectRef object = c->object;
    release(c);
    CFRelease(object);
  }
  return NULL;
}

// 停下正在进行的采集并收回它的一切。调用时持有 gate，状态是 TURN_RUNNING；等待期间放开 gate，返回时状态是 TURN_FREE
static void collect(struct stream *s) {
  struct capture *c = s->capture;
  turn_stop(&s->turns, s, 0);
  s->capture = NULL;
  pthread_mutex_unlock(&s->gate);
  __atomic_store_n(&c->running, false, __ATOMIC_RELEASE);
  link_stop(c->number);                        // 使 link_wait 立即返回
  if (pthread_equal(pthread_self(), c->thread)) {
    // 系统在处理画面时就来停止，也就是在采集线程自己身上。等自己结束会永远等下去，所以让它回去之后自己收尾
    link_log("stream %u stopped by its own thread", s->index);
    CFRetain(c->object);
    close_photos(s, c->object, "the camera stopped");
    c->orphan = true;
    pthread_detach(c->thread);
  } else {
    pthread_join(c->thread, NULL);
    release(c);
  }
  pthread_mutex_lock(&s->gate);
  turn_stopped(&s->turns);
  pthread_cond_broadcast(&s->changed);
}

// 等别人启动或停止完，调用时持有 gate。别人正在等本线程结束时返回假：再等下去，两边会永远互相等待
static bool wait_turn(struct stream *s) {
  if (s->turns.phase == TURN_STOPPING && pthread_equal(pthread_self(), s->worker)) return false;
  pthread_cond_wait(&s->changed, &s->gate);
  return true;
}

static OSStatus stream_start(CMBaseObjectRef object) {
  struct stream *s = storage(object);
  enum turn_answer answer;
  pthread_mutex_lock(&s->gate);
  for (;;) {
    // 上一次采集自己结束了（断流）：先收回，否则看起来还在运行
    if (s->turns.phase == TURN_RUNNING && __atomic_load_n(&s->capture->ended, __ATOMIC_ACQUIRE)) { collect(s); continue; }
    if ((answer = turn_start(&s->turns, s)) != TURN_WAIT || !wait_turn(s)) break;
  }
  pthread_mutex_unlock(&s->gate);
  if (answer == TURN_WAIT) { link_error("stream %u does NOT start, it is being stopped", s->index); return kCMBaseObjectError_ValueNotAvailable; }
  if (answer != TURN_GO) return 0;             // 已经在运行

  struct capture *c = prepare(object, s);
  if (c) c->turn = s->turns.number;            // 正在启动的只有这里，编号不会变
  int error = c ? link_start(s->index, &c->number) : kCMBaseObjectError_AllocationFailed;
  if (!error) {
    c->running = true;
    pthread_mutex_lock(&s->lock);
    photos_open(&s->photos);
    pthread_mutex_unlock(&s->lock);
    if ((error = pthread_create(&c->thread, NULL, run, c))) {
      close_photos(s, object, "the camera did not start");
      link_stop(c->number);
    }
  }
  if (error) link_error("stream %u does NOT start (%x)", s->index, error);
  else link_log("stream %u started, %ux%u", s->index, c->width, c->height);
  if (error && c) { release(c); c = NULL; }
  pthread_mutex_lock(&s->gate);
  s->capture = c;
  if (c) s->worker = c->thread;
  turn_started(&s->turns, !error);
  pthread_cond_broadcast(&s->changed);
  pthread_mutex_unlock(&s->gate);
  return !error ? 0 : error == kCMBaseObjectError_AllocationFailed ? error : kCMBaseObjectError_ValueNotAvailable;
}

OSStatus stream_stop(CMBaseObjectRef object) {
  struct stream *s = storage(object);
  pthread_mutex_lock(&s->gate);
  while (s->turns.phase != TURN_FREE) {
    if (s->turns.phase == TURN_RUNNING) { collect(s); link_log("stream %u stopped", s->index); break; }
    if (!wait_turn(s)) break;
  }
  pthread_mutex_unlock(&s->gate);
  return 0;
}

bool stream_running(CMBaseObjectRef object, uint32_t turn) {
  struct stream *s = storage(object);
  pthread_mutex_lock(&s->gate);
  const bool running = turn_running(&s->turns, s, turn);
  pthread_mutex_unlock(&s->gate);
  return running;
}

// 系统把画面包成 CMSampleBuffer 之后要求补上拍摄信息
static OSStatus stream_attach(CMBaseObjectRef object, CMSampleBufferRef sample, CFTypeRef options) {
  (void)object; (void)options;
  CVPixelBufferRef image = (CVPixelBufferRef)CMSampleBufferGetImageBuffer(sample);
  CFTypeRef metadata = image ? CVBufferCopyAttachment(image, ATTACHMENT, NULL) : NULL;
  if (!metadata) return 0;
  // 下游会往里面加东西，所以每次给一份可以修改的
  CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, metadata);
  CMSetAttachment(sample, CFSTR("MetadataDictionary"), copy, kCMAttachmentMode_ShouldPropagate);
  CFRelease(copy);
  CFRelease(metadata);
  return 0;
}

// ---- 对象 ----

static OSStatus stream_invalidate(CMBaseObjectRef object) { return stream_stop(object); }
static void stream_finalize(CMBaseObjectRef object) {
  struct stream *s = storage(object);
  for (int i = 0; i < OUTPUTS; i++) { replace((CFTypeRef *)&s->outputs[i].pool, NULL); replace(&s->outputs[i].handlers, NULL); }
  values_free(&s->values);
  pthread_mutex_destroy(&s->lock);
  pthread_mutex_destroy(&s->gate);
  pthread_cond_destroy(&s->changed);
}
static CFStringRef stream_describe(CMBaseObjectRef object) { (void)object; return CFRetain(CFSTR("T870 camera stream")); }

static const CMBaseClass base = {.version = 1, .storage = sizeof(struct stream), .invalidate = stream_invalidate, .finalize = stream_finalize,
                                 .describe = stream_describe, .copy = stream_copy, .set = stream_set};
static const FigCaptureStreamClass class = {.version = 2, .start = stream_start, .stop = stream_stop, .attach = stream_attach};
static const CMBaseVTable table = {NULL, &base, &class};

OSStatus stream_create(uint32_t index, CMBaseObjectRef *out) {
  const OSStatus status = CMDerivedObjectCreate(kCFAllocatorDefault, &table, FigCaptureStreamGetClassID(), out);
  if (status) return status;
  struct stream *s = storage(*out);          // 系统已经清零
  pthread_mutex_init(&s->lock, NULL);
  pthread_mutex_init(&s->gate, NULL);
  pthread_cond_init(&s->changed, NULL);
  s->index = index;
  values_init(&s->values, index ? "stream 1" : "stream 0");
  declare(s, &link_info()->stream[index]);
  return 0;
}
