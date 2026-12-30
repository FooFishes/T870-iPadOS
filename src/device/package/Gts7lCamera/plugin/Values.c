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

void text_of(CFTypeRef value, char *text, size_t size) {
  text[0] = 0;
  CFStringRef words = value ? CFGetTypeID(value) == CFStringGetTypeID() ? CFRetain(value) : CFCopyDescription(value) : NULL;
  if (!words) { snprintf(text, size, "nothing"); return; }
  if (!CFStringGetCString(words, text, (CFIndex)size, kCFStringEncodingUTF8)) snprintf(text, size, "(long)");
  CFRelease(words);
  for (char *c = text; *c; c++) if (*c == '\n' || *c == '\t') *c = ' ';
}

void values_init(struct values *v, const char *name) { *v = (struct values){name, dictionary(), dictionary(), dictionary()}; }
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
  put(v->supported, key, about);
  if (value) CFDictionarySetValue(v->current, key, value);
}

// 同一个名字的同一种操作只记一次，否则每帧都会写日志
static void note(struct values *v, const char *what, CFStringRef key, CFTypeRef value, OSStatus status) {
  char name[96], tag[128], text[320];
  text_of(key, name, sizeof(name));
  snprintf(tag, sizeof(tag), "%s %s %d", what, name, status != 0);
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
