#include "system.h"
#include "../../plugin/Objc.h"
int strcmp(const char *, const char *);
size_t strlen(const char *);
char *strdup(const char *);
void abort(void);

// ---- 对象。第一个字与编译器生成的常量字符串相同，所以能分辨 ----
enum kind { STRING = 1, NUMBER, BOOLEAN, DICTIONARY, ARRAY, OTHER };
struct any { const void *isa; int kind, references; void (*finish)(struct any *); };
struct constant { const void *isa; int flags; const char *text; long length; };
struct text { struct any any; char *text; };
struct value { struct any any; double number; };
struct list { struct any any; CFTypeRef *keys, *values; long count; };
int __CFConstantStringClassReference[32];
static const int ours;
extern void *_NSConcreteGlobalBlock[32], *_NSConcreteStackBlock[32];
void *_NSConcreteGlobalBlock[32], *_NSConcreteStackBlock[32];

static const void *isa(CFTypeRef v) { return *(const void *const *)v; }
static struct any *own(CFTypeRef v) { return isa(v) == &ours ? (struct any *)v : NULL; }
static void *make(size_t size, int kind, void (*finish)(struct any *)) {
  struct any *a = calloc(1, size);
  *a = (struct any){&ours, kind, 1, finish};
  return a;
}
CFTypeRef CFRetain(CFTypeRef v) { if (own(v)) __atomic_fetch_add(&own(v)->references, 1, __ATOMIC_RELAXED); return v; }
void CFRelease(CFTypeRef v) {
  struct any *a = own(v);
  if (!a || a->kind == BOOLEAN) return;
  const int left = __atomic_sub_fetch(&a->references, 1, __ATOMIC_ACQ_REL);
  if (left < 0) { printf("released too often\n"); abort(); }
  if (left) return;
  if (a->finish) a->finish(a);
  free(a);
}
static const char *chars(CFTypeRef v) { return isa(v) == __CFConstantStringClassReference ? ((const struct constant *)v)->text : ((const struct text *)v)->text; }
unsigned long CFGetTypeID(CFTypeRef v) { return isa(v) == __CFConstantStringClassReference ? STRING : own(v) ? (unsigned long)own(v)->kind : OTHER; }
Boolean CFEqual(CFTypeRef a, CFTypeRef b) {
  if (a == b) return true;
  const unsigned long kind = CFGetTypeID(a);
  if (kind != CFGetTypeID(b)) return false;
  return kind == STRING ? !strcmp(chars(a), chars(b)) : kind == NUMBER && ((const struct value *)a)->number == ((const struct value *)b)->number;
}
unsigned long CFHash(CFTypeRef v) { return (unsigned long)v; }
unsigned long CFDictionaryGetTypeID(void) { return DICTIONARY; }
unsigned long CFStringGetTypeID(void) { return STRING; }
unsigned long CFNumberGetTypeID(void) { return NUMBER; }
unsigned long CFBooleanGetTypeID(void) { return BOOLEAN; }

static void finish_text(struct any *a) { free(((struct text *)a)->text); }
CFStringRef CFStringCreateWithCString(CFAllocatorRef allocator, const char *from, uint32_t encoding) {
  (void)allocator; (void)encoding;
  struct text *t = make(sizeof(*t), STRING, finish_text);
  t->text = strdup(from);
  return (CFStringRef)t;
}
CFStringRef CFCopyDescription(CFTypeRef v) {
  char words[40];
  if (CFGetTypeID(v) == NUMBER) snprintf(words, sizeof(words), "%g", ((const struct value *)v)->number); else snprintf(words, sizeof(words), "kind %lu", CFGetTypeID(v));
  return CFStringCreateWithCString(NULL, words, 0);
}
Boolean CFStringGetCString(CFStringRef s, char *out, CFIndex room, uint32_t encoding) { (void)encoding; return snprintf(out, (size_t)room, "%s", chars(s)) < room; }

const CFAllocatorRef kCFAllocatorDefault;
static struct value yes = {{&ours, BOOLEAN, 1, NULL}, 1}, no = {{&ours, BOOLEAN, 1, NULL}, 0};
const CFBooleanRef kCFBooleanTrue = (CFBooleanRef)&yes, kCFBooleanFalse = (CFBooleanRef)&no;
const CFTypeRef kCFNull = &no;
Boolean CFBooleanGetValue(CFBooleanRef b) { return b == kCFBooleanTrue; }
CFNumberRef CFNumberCreate(CFAllocatorRef allocator, CFIndex type, const void *from) {
  (void)allocator;
  struct value *v = make(sizeof(*v), NUMBER, NULL);
  v->number = type == kCFNumberDoubleType ? *(const double *)from : *(const int32_t *)from;
  return (CFNumberRef)v;
}
Boolean CFNumberGetValue(CFNumberRef n, CFIndex type, void *out) {
  if (type == kCFNumberDoubleType) *(double *)out = ((const struct value *)n)->number; else *(int32_t *)out = (int32_t)((const struct value *)n)->number;
  return true;
}

const struct CFCallBacks kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks, kCFTypeArrayCallBacks;
static void finish_list(struct any *a) {
  struct list *l = (struct list *)a;
  for (long i = 0; i < l->count; i++) { if (l->keys) CFRelease(l->keys[i]); CFRelease(l->values[i]); }
  free(l->keys);
  free(l->values);
}
void *realloc(void *, size_t);
static void append(struct list *l, CFTypeRef key, CFTypeRef value) {
  l->values = realloc(l->values, (size_t)(l->count + 1) * sizeof(CFTypeRef));
  if (key) { l->keys = realloc(l->keys, (size_t)(l->count + 1) * sizeof(CFTypeRef)); l->keys[l->count] = CFRetain(key); }
  l->values[l->count++] = CFRetain(value);
}
static long find(const struct list *l, CFTypeRef key) { for (long i = 0; i < l->count; i++) if (CFEqual(l->keys[i], key)) return i; return -1; }
CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef a, CFIndex n, const struct CFCallBacks *k, const struct CFCallBacks *v) {
  (void)a; (void)n; (void)k; (void)v;
  return make(sizeof(struct list), DICTIONARY, finish_list);
}
CFMutableDictionaryRef CFDictionaryCreateMutableCopy(CFAllocatorRef a, CFIndex n, CFDictionaryRef from) {
  (void)a; (void)n;
  struct list *l = make(sizeof(*l), DICTIONARY, finish_list);
  const struct list *old = (const struct list *)from;
  for (long i = 0; i < old->count; i++) append(l, old->keys[i], old->values[i]);
  return (CFMutableDictionaryRef)l;
}
CFTypeRef CFDictionaryGetValue(CFDictionaryRef d, const void *key) { const struct list *l = (const struct list *)d; const long i = find(l, key); return i < 0 ? NULL : l->values[i]; }
void CFDictionarySetValue(CFMutableDictionaryRef d, const void *key, const void *value) {
  struct list *l = (struct list *)d;
  const long i = find(l, key);
  if (i < 0) { append(l, key, value); return; }
  CFTypeRef old = l->values[i];
  l->values[i] = CFRetain(value);
  CFRelease(old);
}
void CFDictionaryRemoveValue(CFMutableDictionaryRef d, const void *key) {
  struct list *l = (struct list *)d;
  const long i = find(l, key);
  if (i < 0) return;
  CFTypeRef k = l->keys[i], v = l->values[i];
  l->count--;
  l->keys[i] = l->keys[l->count];
  l->values[i] = l->values[l->count];
  CFRelease(k);
  CFRelease(v);
}
void CFDictionaryApplyFunction(CFDictionaryRef d, void (*f)(const void *, const void *, void *), void *context) {
  const struct list *l = (const struct list *)d;
  for (long i = 0; i < l->count; i++) f(l->keys[i], l->values[i], context);
}
CFMutableArrayRef CFArrayCreateMutable(CFAllocatorRef a, CFIndex n, const struct CFCallBacks *c) { (void)a; (void)n; (void)c; return make(sizeof(struct list), ARRAY, finish_list); }
void CFArrayAppendValue(CFMutableArrayRef a, const void *value) { append((struct list *)a, NULL, value); }

CFDictionaryRef CGRectCreateDictionaryRepresentation(CGRect r) {
  const double parts[] = {r.x, r.y, r.width, r.height};
  const CFStringRef names[] = {CFSTR("X"), CFSTR("Y"), CFSTR("Width"), CFSTR("Height")};
  CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
  for (int i = 0; i < 4; i++) { CFNumberRef n = CFNumberCreate(NULL, kCFNumberDoubleType, &parts[i]); CFDictionarySetValue(d, names[i], n); CFRelease(n); }
  return d;
}
Boolean CGRectMakeWithDictionaryRepresentation(CFDictionaryRef d, CGRect *r) {
  return CFNumberGetValue(CFDictionaryGetValue(d, CFSTR("X")), kCFNumberDoubleType, &r->x) && CFNumberGetValue(CFDictionaryGetValue(d, CFSTR("Y")), kCFNumberDoubleType, &r->y) &&
         CFNumberGetValue(CFDictionaryGetValue(d, CFSTR("Width")), kCFNumberDoubleType, &r->width) && CFNumberGetValue(CFDictionaryGetValue(d, CFSTR("Height")), kCFNumberDoubleType, &r->height);
}

// ---- CoreMedia、CoreVideo ----
struct OpaqueCMBaseObject { struct any any; const CMBaseVTable *table; void *storage; };
static void finish_object(struct any *a) {
  struct OpaqueCMBaseObject *o = (struct OpaqueCMBaseObject *)a;
  if (o->table->base->invalidate) o->table->base->invalidate(o);
  if (o->table->base->finalize) o->table->base->finalize(o);
  free(o->storage);
}
OSStatus CMDerivedObjectCreate(CFAllocatorRef allocator, const CMBaseVTable *table, unsigned long class, CMBaseObjectRef *out) {
  (void)allocator; (void)class;
  struct OpaqueCMBaseObject *o = make(sizeof(*o), OTHER, finish_object);
  o->table = table;
  o->storage = calloc(1, table->base->storage);
  *out = o;
  return 0;
}
void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef o) { return o->storage; }
const CMBaseVTable *CMBaseObjectGetVTable(CMBaseObjectRef o) { return o->table; }
unsigned long FigCaptureStreamGetClassID(void) { return 1; }
unsigned long VTVideoEncoderGetClassID(void) { return 2; }
CMTime CMClockMakeHostTimeFromSystemUnits(uint64_t at) { return (CMTime){(int64_t)at, 1000000000, 1, 0}; }
double session_behind;
static CFTypeRef host_clock(void) { static CFTypeRef clock; if (!clock) clock = CFStringCreateWithCString(NULL, "host", 0); return clock; }
CMClockRef CMClockGetHostTimeClock(void) { return (CMClockRef)host_clock(); }
CMTime CMClockGetTime(CMClockRef clock) { return (CMTime){(int64_t)mach_absolute_time() - (clock == (CMClockRef)host_clock() ? 0 : (int64_t)(session_behind * 1e9)), 1000000000, 1, 0}; }
CMTime CMTimeMakeFromDictionary(CFDictionaryRef d) { double s = 0; CFNumberGetValue(CFDictionaryGetValue(d, CFSTR("seconds")), kCFNumberDoubleType, &s); return (CMTime){(int64_t)(s * 1e6), 1000000, 1, 0}; }
OSStatus CMVideoFormatDescriptionCreate(CFAllocatorRef a, uint32_t type, int32_t w, int32_t h, CFDictionaryRef e, CMFormatDescriptionRef *out) {
  (void)a; (void)type; (void)w; (void)h; (void)e;
  *out = make(sizeof(struct any), OTHER, NULL);
  return 0;
}
CFTypeRef CMSampleBufferGetImageBuffer(CMSampleBufferRef s) { (void)s; return NULL; }
CFTypeRef CVBufferCopyAttachment(CVPixelBufferRef b, CFStringRef key, uint32_t *mode) { (void)b; (void)key; (void)mode; return NULL; }
void CMSetAttachment(CFTypeRef t, CFStringRef key, CFTypeRef value, uint32_t mode) { (void)t; (void)key; (void)value; (void)mode; }

const CFStringRef kCVPixelBufferWidthKey = CFSTR("Width"), kCVPixelBufferHeightKey = CFSTR("Height"), kCVPixelBufferPixelFormatTypeKey = CFSTR("Format"),
    kCVPixelBufferIOSurfacePropertiesKey = CFSTR("Surface"), kCVImageBufferYCbCrMatrixKey = CFSTR("Matrix"), kCVImageBufferYCbCrMatrix_ITU_R_601_4 = CFSTR("601"),
    kCVImageBufferColorPrimariesKey = CFSTR("Primaries"), kCVImageBufferColorPrimaries_ITU_R_709_2 = CFSTR("709"), kCVImageBufferTransferFunctionKey = CFSTR("Transfer"),
    kCVImageBufferTransferFunction_ITU_R_709_2 = CFSTR("709");
Boolean pool_fails;
struct shape { struct any any; int32_t width, height, format; uint8_t *data; };
static void finish_picture(struct any *a) { free(((struct shape *)a)->data); }
static int32_t entry(CFDictionaryRef d, CFStringRef key) { int32_t n = 0; CFNumberGetValue(CFDictionaryGetValue(d, key), kCFNumberSInt32Type, &n); return n; }
int32_t CVPixelBufferPoolCreate(CFAllocatorRef a, CFDictionaryRef pool, CFDictionaryRef want, CVPixelBufferPoolRef *out) {
  (void)a; (void)pool;
  struct shape *s = make(sizeof(*s), OTHER, NULL);
  s->width = entry(want, kCVPixelBufferWidthKey); s->height = entry(want, kCVPixelBufferHeightKey); s->format = entry(want, kCVPixelBufferPixelFormatTypeKey);
  *out = (CVPixelBufferPoolRef)s;
  return 0;
}
int32_t CVPixelBufferPoolCreatePixelBuffer(CFAllocatorRef a, CVPixelBufferPoolRef pool, CVPixelBufferRef *out) {
  (void)a;
  if (__atomic_load_n(&pool_fails, __ATOMIC_ACQUIRE)) return -6662;
  const struct shape *p = (const struct shape *)pool;
  struct shape *s = make(sizeof(*s), OTHER, finish_picture);
  s->width = p->width; s->height = p->height; s->format = p->format;
  s->data = malloc((size_t)(p->width * p->height * 4));
  *out = (CVPixelBufferRef)s;
  return 0;
}
static struct shape *shape(CVPixelBufferRef b) { return (struct shape *)b; }
int32_t CVPixelBufferLockBaseAddress(CVPixelBufferRef b, uint64_t flags) { (void)b; (void)flags; return 0; }
int32_t CVPixelBufferUnlockBaseAddress(CVPixelBufferRef b, uint64_t flags) { (void)b; (void)flags; return 0; }
void *CVPixelBufferGetBaseAddress(CVPixelBufferRef b) { return shape(b)->data; }
size_t CVPixelBufferGetBytesPerRow(CVPixelBufferRef b) { return (size_t)shape(b)->width * 4; }
void *CVPixelBufferGetBaseAddressOfPlane(CVPixelBufferRef b, size_t plane) { return shape(b)->data + (plane ? shape(b)->width * shape(b)->height : 0); }
size_t CVPixelBufferGetBytesPerRowOfPlane(CVPixelBufferRef b, size_t plane) { (void)plane; return (size_t)shape(b)->width; }
size_t CVPixelBufferGetWidth(CVPixelBufferRef b) { return (size_t)shape(b)->width; }
size_t CVPixelBufferGetHeight(CVPixelBufferRef b) { return (size_t)shape(b)->height; }
uint32_t CVPixelBufferGetPixelFormatType(CVPixelBufferRef b) { return (uint32_t)shape(b)->format; }
void CVBufferSetAttachment(CVPixelBufferRef b, CFStringRef key, CFTypeRef value, uint32_t mode) { (void)b; (void)key; (void)value; (void)mode; }

struct opaqueCMSampleBuffer { struct any any; double at, duration; long samples; CFTypeRef action, trim; };
static void finish_sample(struct any *a) { struct opaqueCMSampleBuffer *s = (struct opaqueCMSampleBuffer *)a; if (s->action) CFRelease(s->action); if (s->trim) CFRelease(s->trim); }
CMSampleBufferRef sample(double at, double duration, long samples, const char *action, double trim) {
  struct opaqueCMSampleBuffer *s = make(sizeof(*s), OTHER, finish_sample);
  s->at = at; s->duration = duration; s->samples = samples;
  if (action) s->action = CFStringCreateWithCString(NULL, action, 0);
  if (trim > 0) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberDoubleType, &trim);
    CFDictionarySetValue(d, CFSTR("seconds"), n);
    CFRelease(n);
    s->trim = d;
  }
  return s;
}
static CMTime time_of(double s) { return (CMTime){(int64_t)(s * 1e6 + 0.5), 1000000, 1, 0}; }
CFTypeRef CMSampleBufferGetDataBuffer(CMSampleBufferRef s) { return s->action ? NULL : s; }
CMTime CMSampleBufferGetPresentationTimeStamp(CMSampleBufferRef s) { return time_of(s->at); }
CMTime CMSampleBufferGetDuration(CMSampleBufferRef s) { return time_of(s->duration); }
CFIndex CMSampleBufferGetNumSamples(CMSampleBufferRef s) { return s->samples; }
size_t CMSampleBufferGetTotalSampleSize(CMSampleBufferRef s) { return (size_t)s->samples * 100; }
CMFormatDescriptionRef CMSampleBufferGetFormatDescription(CMSampleBufferRef s) { (void)s; return NULL; }
uint32_t CMFormatDescriptionGetMediaType(CMFormatDescriptionRef f) { (void)f; return 0; }
const AudioStreamBasicDescription *CMAudioFormatDescriptionGetStreamBasicDescription(CMFormatDescriptionRef f) { (void)f; return NULL; }
CFTypeRef CMGetAttachment(CFTypeRef target, CFStringRef key, uint32_t *mode) {
  (void)mode;
  const struct opaqueCMSampleBuffer *s = target;
  return CFEqual(key, CFSTR("FileWriterAction")) ? s->action : CFEqual(key, CFSTR("TrimDurationAtStart")) ? s->trim : NULL;
}

// ---- 通知：和系统一样按顺序在另一个线程上发出 ----
struct block { const void *isa; int flags, reserved; void (*invoke)(void *); const struct { unsigned long reserved, size; } *about; };
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t queue_changed;
static struct block *pending[256];
static unsigned first_one, last_one;
static bool held;
static void *serve(void *context) {
  (void)context;
  pthread_mutex_lock(&queue_lock);
  for (;;) {
    while (held || first_one == last_one) pthread_cond_wait(&queue_changed, &queue_lock);
    struct block *b = pending[first_one++ % 256];
    pthread_mutex_unlock(&queue_lock);
    b->invoke(b);
    free(b);
    pthread_mutex_lock(&queue_lock);
  }
  return NULL;
}
void notices_hold(bool hold) { pthread_mutex_lock(&queue_lock); held = hold; pthread_cond_broadcast(&queue_changed); pthread_mutex_unlock(&queue_lock); }
void *dispatch_queue_create(const char *name, const void *attributes) {
  (void)name; (void)attributes;
  pthread_t thread;
  pthread_create(&thread, NULL, serve, NULL);
  pthread_detach(thread);
  return &queue_lock;
}
void dispatch_async(void *queue, void *work) {
  (void)queue;
  const struct block *b = work;
  struct block *copy = malloc(b->about->size);
  memcpy(copy, b, b->about->size);
  pthread_mutex_lock(&queue_lock);
  if (last_one - first_one >= 256) { printf("too many notices\n"); abort(); }
  pending[last_one++ % 256] = copy;
  pthread_cond_broadcast(&queue_changed);
  pthread_mutex_unlock(&queue_lock);
}
static unsigned lost, photos;
static CFTypeRef center(void) { return NULL; }
static OSStatus post(CFTypeRef c, CFStringRef name, CFTypeRef object, CFDictionaryRef payload) {
  (void)c; (void)object; (void)payload;
  __atomic_fetch_add(CFEqual(name, CFSTR("FrameReceiveTimeout")) ? &lost : &photos, 1, __ATOMIC_ACQ_REL);
  return 0;
}
unsigned notices(const char *name) { return __atomic_load_n(!strcmp(name, "lost") ? &lost : &photos, __ATOMIC_ACQUIRE); }

// ---- 其他 ----
void *fake_encoder(void);
static CFStringRef text_lost = CFSTR("FrameReceiveTimeout"), text_photo = CFSTR("StillImageCaptureFailure");
static void register_defaults(CFDictionaryRef d) { (void)d; }
void *fake_dlsym(void *library, const char *name) {
  (void)library;
  static const struct { const char *name; const void *address; } table[] = {{"FigCaptureDeviceGetNotificationCenter", (void *)center}, {"CMNotificationCenterPostNotification", (void *)post},
    {"kFigCaptureStreamNotification_FrameReceiveTimeout", &text_lost}, {"kFigCaptureStreamNotification_StillImageCaptureFailure", &text_photo},
    {"_CFXPreferencesRegisterDefaultValues", (void *)register_defaults}};
  for (size_t i = 0; i < sizeof(table) / sizeof(*table); i++) if (!strcmp(table[i].name, name)) return (void *)table[i].address;
  return !strcmp(name, "H264VideoEncoder_CreateInstance") ? fake_encoder() : NULL;
}
void *fake_dlopen(const char *path, int mode) { (void)path; (void)mode; return &held; }
CFIndex CFPreferencesGetAppIntegerValue(CFStringRef key, CFStringRef domain, Boolean *found) { (void)key; (void)domain; *found = true; return 0; }
CFMutableDictionaryRef IOServiceMatching(const char *name) { (void)name; return CFDictionaryCreateMutable(NULL, 0, NULL, NULL); }
io_object_t IORegistryEntryFromPath(uint32_t port, const char *path) { (void)port; (void)path; return 1; }
CFTypeRef IORegistryEntryCreateCFProperty(io_object_t o, CFStringRef key, CFAllocatorRef a, uint32_t options) { (void)o; (void)a; (void)options; return CFRetain(key); }
int IOObjectRelease(io_object_t o) { (void)o; return 0; }
uint32_t mach_task_self_;
int mach_timebase_info(struct timebase *t) { *t = (struct timebase){1, 1}; return 0; }
int fake_setname(const char *name) { (void)name; return 0; }
int pthread_set_qos_class_self_np(unsigned class, int priority) { (void)class; (void)priority; return 0; }
const char *getprogname(void) { return "test"; }

selector sel_registerName(const char *name) { return name; }
object objc_getClass(const char *name) { return name; }
const void *class_getInstanceMethod(object class, selector name) {
  for (size_t i = 0; i < sizeof(methods) / sizeof(*methods); i++) if (methods[i].name && !strcmp(methods[i].class_name, class) && !strcmp(methods[i].name, name)) return &methods[i];
  return NULL;
}
void *method_getImplementation(const void *m) { return ((const struct method *)m)->code; }
void *method_setImplementation(const void *m, void *code) { struct method *slot = (struct method *)m; void *old = slot->code; slot->code = code; return old; }
