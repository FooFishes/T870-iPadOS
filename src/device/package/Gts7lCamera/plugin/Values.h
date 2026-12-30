// 属性表：CMCapture 通过名字读写相机的上百个属性。这里保存我们提供的那些，并把每个被问到的名字记进日志一次
#pragma once
#include "Apple.h"

struct values {
  const char *name;                     // 日志里的名字
  CFMutableDictionaryRef supported;     // 名字 → {PropertyType, ReadWriteStatus}
  CFMutableDictionaryRef current;       // 名字 → 值
  CFMutableDictionaryRef asked;         // 已经记过日志的名字
};

void values_init(struct values *v, const char *name);
void values_free(struct values *v);
// type 是 String、Number、Boolean、Collection、Clock；access 是 ReadOnly、ReadWrite、WriteOnly。value 可以为空，这里保留一份引用
void values_add(struct values *v, CFStringRef key, CFStringRef type, CFStringRef access, CFTypeRef value);
OSStatus values_copy(struct values *v, CFStringRef key, void *out);
OSStatus values_set(struct values *v, CFStringRef key, CFTypeRef value);

CFNumberRef number(int32_t value);
CFNumberRef real(double value);
void put(CFMutableDictionaryRef d, CFStringRef key, CFTypeRef value);       // 放进去之后释放 value
CFMutableDictionaryRef dictionary(void);
int32_t integer(CFDictionaryRef d, CFStringRef key, int32_t otherwise);
void text_of(CFTypeRef value, char *text, size_t size);                      // 供日志使用的描述，换行变成空格，地址变成 #
// 地址（和很长的数字，例如时间）每次都不同，换成 # 之后相同的行才能合并
void simplify(char *text, bool numbers);
