// 从 C 里使用 Objective-C 对象
#pragma once
#include "Apple.h"

typedef const void *object;
typedef const void *selector;
void objc_msgSend(void);
selector sel_registerName(const char *);
object objc_getClass(const char *);
object objc_allocateClassPair(object parent, const char *name, size_t extra);
void objc_registerClassPair(object class);
Boolean class_addMethod(object class, selector name, void *code, const char *types);
const void *class_getInstanceMethod(object class, selector name);
const void *class_getClassMethod(object class, selector name);
void *method_getImplementation(const void *method);        // 先取出原来的再替换：替换之后别的线程随时会调用
void *method_setImplementation(const void *method, void *code);

// 没有参数的方法。对象为空时返回空
static inline object send(object target, const char *name) { return target ? ((object (*)(object, selector))objc_msgSend)(target, sel_registerName(name)) : NULL; }

// 换掉一个类自己的方法，old 得到原来的。找不到时返回假，什么也不改
static inline bool replace_method(const char *class_name, const char *name, void *code, void **old) {
  object class = objc_getClass(class_name);
  const void *method = class ? class_getInstanceMethod(class, sel_registerName(name)) : NULL;
  if (!method) return false;
  *old = method_getImplementation(method);
  method_setImplementation(method, code);
  return true;
}
