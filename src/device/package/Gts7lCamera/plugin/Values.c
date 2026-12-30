#include "Values.h"
#include "Link.h"

CFMutableDictionaryRef dictionary(void) { return CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks); }
CFNumberRef number(int32_t value) { return CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &value); }
CFNumberRef real(double value) { return CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &value); }
void put(CFMutableDictionaryRef d, CFStringRef key, CFTypeRef value) {
  if (!value) return;
  CFDictionarySetValue(d, key, value);
  CFRelease(value);
}
int32_t integer(CFDictionaryRef d, CFStringRef key, int32_t otherwise) {
  CFTypeRef value = d ? CFDictionaryGetValue(d, key) : NULL;
  if (value && CFGetTypeID(value) == CFNumberGetTypeID()) CFNumberGetValue(value, kCFNumberSInt32Type, &otherwise);
  return otherwise;
}

void simplify(char *text, bool numbers) {
  char *out = text;
  for (const char *in = text; *in;) {
    size_t digits = 0;
    const bool address = in[0] == '0' && in[1] == 'x';
    for (const char *c = address ? in + 2 : in; (*c >= '0' && *c <= '9') || (address && *c >= 'a' && *c <= 'f'); c++) digits++;
    if (address || (numbers && digits >= 7)) { *out++ = '#'; in += digits + (address ? 2 : 0); }
    else if (digits) while (digits--) *out++ = *in++;
    else { *out++ = *in == '\n' ? ' ' : *in; in++; }
  }
  *out = 0;
}

void text_of(CFTypeRef value, char *text, size_t size) {
  text[0] = 0;
  CFStringRef words = value ? CFGetTypeID(value) == CFStringGetTypeID() ? CFRetain(value) : CFCopyDescription(value) : NULL;
  if (!words) { snprintf(text, size, "nothing"); return; }
  const size_t room = 16384;                            // 系统的字典写出来常有几千字，先取全部，再截到需要的长度
  char *all = malloc(room);
  if (!all || !CFStringGetCString(words, all, (CFIndex)room, kCFStringEncodingUTF8)) snprintf(text, size, "(long)");
  else {
    size_t n = 0;
    simplify(all, false);
    for (const char *c = all; *c && n + 1 < size; c++) {
      const bool blank = *c == '\n' || *c == '\t' || *c == ' ';
      if (!blank) text[n++] = *c; else if (n && text[n - 1] != ' ') text[n++] = ' ';
    }
    text[n] = 0;
  }
  free(all);
  CFRelease(words);
}

// CMCapture 先查「支持的属性」表，没有的名字直接当作错误，不会来问插件，所以在插件里看不到。
// 查表时一定会算名字的散列值，借这个机会把没有声明的名字记下来
static pthread_mutex_t names = PTHREAD_MUTEX_INITIALIZER;
static CFMutableDictionaryRef declared, missing;
static bool first(CFMutableDictionaryRef *seen, CFTypeRef key) {
  pthread_mutex_lock(&names);
  if (!*seen) *seen = dictionary();
  const bool new = !CFDictionaryGetValue(*seen, key);
  if (new) CFDictionarySetValue(*seen, key, kCFBooleanTrue);
  pthread_mutex_unlock(&names);
  return new;
}
static unsigned long hash_name(const void *key) {
  pthread_mutex_lock(&names);
  const bool known = declared && CFDictionaryGetValue(declared, key);
  pthread_mutex_unlock(&names);
  if (!known && first(&missing, key)) {
    char text[96];
    text_of(key, text, sizeof(text));
    link_log("not declared: %s", text);
  }
  return CFHash(key);
}
static CFMutableDictionaryRef supported_table(void) {
  struct CFCallBacks keys = kCFTypeDictionaryKeyCallBacks;
  keys.opaque[5] = (long)hash_name;
  return CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &keys, &kCFTypeDictionaryValueCallBacks);
}

void values_init(struct values *v, const char *name) { *v = (struct values){name, supported_table(), dictionary(), dictionary()}; }
void values_free(struct values *v) {
  if (v->supported) CFRelease(v->supported);
  if (v->current) CFRelease(v->current);
  if (v->asked) CFRelease(v->asked);
  *v = (struct values){v->name, NULL, NULL, NULL};
}

void values_add(struct values *v, CFStringRef key, CFStringRef type, CFStringRef access, CFTypeRef value) {
  CFMutableDictionaryRef about = dictionary();
  CFDictionarySetValue(about, CFSTR("PropertyType"), type);
  CFDictionarySetValue(about, CFSTR("ReadWriteStatus"), access);
  first(&declared, key);
  put(v->supported, key, about);
  if (value) CFDictionarySetValue(v->current, key, value);
}

// 同一个名字的同一种操作只记一次，否则每帧都会写日志
static void note(struct values *v, const char *what, CFStringRef key, CFTypeRef value, OSStatus status) {
  char name[96], tag[128], text[320];
  text_of(key, name, sizeof(name));
  snprintf(tag, sizeof(tag), "%s %s %d", what, name, (int)status);
  extern CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char *, uint32_t);
  CFStringRef once = CFStringCreateWithCString(kCFAllocatorDefault, tag, kCFStringEncodingUTF8);
  if (!once) return;
  const bool seen = CFDictionaryGetValue(v->asked, once) != NULL;
  if (!seen) CFDictionarySetValue(v->asked, once, kCFBooleanTrue);
  CFRelease(once);
  if (seen) return;
  text_of(value, text, sizeof(text));
  link_log("%s: %s %s -> %d, %s", v->name, what, name, (int)status, text);
}

OSStatus values_copy(struct values *v, CFStringRef key, void *out) {
  if (!key || !out) return kCMBaseObjectError_ParamErr;
  CFTypeRef value = CFEqual(key, CFSTR("SupportedPropertiesDictionary")) ? v->supported : CFDictionaryGetValue(v->current, key);
  const bool known = value || CFDictionaryGetValue(v->supported, key);
  const OSStatus status = value ? 0 : known ? kCMBaseObjectError_ValueNotAvailable : kCMBaseObjectError_PropertyNotFound;
  *(CFTypeRef *)out = value ? CFRetain(value) : NULL;
  note(v, "get", key, value, status);
  return status;
}

OSStatus values_set(struct values *v, CFStringRef key, CFTypeRef value) {
  if (!key) return kCMBaseObjectError_ParamErr;
  const OSStatus status = CFDictionaryGetValue(v->supported, key) ? 0 : kCMBaseObjectError_PropertyNotFound;
  note(v, "set", key, value, status);
  if (status) return status;
  if (value) CFDictionarySetValue(v->current, key, value); else CFDictionaryRemoveValue(v->current, key);
  return 0;
}
