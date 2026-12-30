// 插件运行在 mediaserverd 里，与 CMCapture 是同一个进程。没有调试线时看不到系统日志，所以把有关相机的部分转进内核日志。
// 平板上只能从日志判断应用为什么没有画面，这些行指出是哪个源文件的哪一行、什么错误码。
// 这个进程里还有声音等许多别的消息，而每一行都要经过这里；消息的格式也没有公开，别的系统版本里可能不同。
// 所以平时一个都不装，只有启动参数 gts7l-camera-log=1 才装，系统版本不是核对过的那个时也不装日志这一项。
// 本插件自己的错误和每次采集、录像的统计不经过这里，一直都有
#include "Watch.h"
#include "Codecs.h"
#include "Encoder.h"
#include "Link.h"
#include "Metal.h"
#include "Movie.h"
#include "Objc.h"
#include "Photo.h"
#include "Values.h"

typedef void *(*exception_filter)(void *exception);
exception_filter objc_setExceptionPreprocessor(exception_filter);
typedef void (^log_hook)(uint8_t type, void *message);
log_hook os_log_set_hook(uint8_t least, log_hook hook);     // libsystem_trace 的接口，没有公开
char *os_log_copy_message_string(void *message);

static bool contains(const char *text, const char *word) {
  for (; *text; text++) {
    size_t i = 0;
    while (word[i] && text[i] == word[i]) i++;
    if (!word[i]) return true;
  }
  return false;
}

// 与画面无关而又很多的几个来源：谁在前台、温度、耗电、设备何时关闭。错误（16 以上）仍然要写
static bool noise(const char *text) {
  static const char *const names[] = {"<<<< FigCaptureDisplayLayoutMonitor", "<<<< FigCaptureThermalMonitor", "<<<< FigCapturePowerLog", "<<<< FigCaptureSourceServer",
                                      "<<<< FigCaptureClientApplicationStateMonitor", "<<<< BWFigCaptureDeviceVendor", "_UpdateCameraHistory"};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) if (contains(text, names[i])) return true;
  return false;
}

// 软件 H.264 编码器（VideoProcessing）自己写的错误。它遇到错误时常常只写一行，然后照样继续
static bool from_encoder(const char *text) {
  static const char *const words[] = {"H.264: ", "H264VideoEncoder", "JVTLib", "Encoder failed", "EncodeFrame}", "EmitFrames}", "PrepareEncode", "Parameters failed",
                                      "CodingParameters Failed", "hwEncoder"};
  for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) if (contains(text, words[i])) return true;
  return false;
}

// 消息里的格式字符串，位置来自对 os_log_copy_message_string 的反汇编。先看它就知道是不是要找的，不用把整行写出来
static bool interesting(uint8_t type, const void *message) {
  const char *format = *(const char *const *)((const char *)message + 0x58);
  return format && (contains(format, "<<<< ") || (type >= 16 && (contains(format, " assert: ") || contains(format, "signalled err") || from_encoder(format))));
}

static void forward(uint8_t type, void *message) {
  static uint32_t lines[2];                    // 错误另外计数，过程写满之后错误仍有余地
  const bool error = type >= 16;
  const uint32_t most = error ? 300 : 600;
  if (__atomic_load_n(&lines[error], __ATOMIC_RELAXED) >= most || !interesting(type, message)) return;
  char *text = os_log_copy_message_string(message);
  if (!text) return;
  // 只要相机的：CMCapture 的每一行都以 <<<< 类名 >>>> 开头。其他内容（声音设备的名称等）不写。
  // 照片和录像还要经过别的库的编码器，它们只写断言和错误码，这两种行里没有名称之类的内容
  const bool ours = contains(text, "<<<< BW") || contains(text, "<<<< FigCapture") || contains(text, "<<<< FigVideoCapture") ||
                    (error && ((contains(text, "<<<< ") && (contains(text, "Fig assert") || contains(text, "signalled err"))) || from_encoder(text)));
  if (ours && (error || !noise(text))) {
    simplify(text, true);
    if ((error ? link_error : link_log)("os %02x: %.400s", type, text) && __atomic_add_fetch(&lines[error], 1, __ATOMIC_RELAXED) == most)
      link_error("no more %s from the system's log", error ? "errors" : "ordinary lines");
  }
  free(text);
}

// CMCapture 遇到不一致的地方会抛出异常，整个 mediaserverd 随之结束，而崩溃报告里没有原因的文字。所以抛出时先记下来
static exception_filter next_filter;
static void *report(void *exception) {
  char text[400];
  text_of(send(exception, "reason"), text, sizeof(text));
  link_error("exception: %s", text);
  return next_filter ? next_filter(exception) : exception;
}

// 相机节点准备缓冲区时，各路输出接到了哪个节点、定下了什么格式
static uintptr_t (*allocate_pools)(object, selector, object);
static uintptr_t show_outputs(object node, selector name, object before) {
  CFArrayRef outputs = send(node, "outputs");
  for (CFIndex i = 0; outputs && i < CFArrayGetCount(outputs); i++) {
    object output = CFArrayGetValueAtIndex(outputs, i), input = send(send(output, "connection"), "input");
    char text[160], to[120], format[160];
    text_of(send(output, "description"), text, sizeof(text));
    text_of(send(send(input, "node"), "description"), to, sizeof(to));
    text_of(send(send(output, "videoFormat"), "description"), format, sizeof(format));
    link_log("node output %s -> %s, format %s", text, input ? to : "NOT CONNECTED", format);
  }
  const uintptr_t result = allocate_pools(node, name, before);
  link_log("node prepared: %x", (uint32_t)result);
  return result;
}

// 日志消息的内部布局（interesting）是在这个版本里核对的
static bool known_system(void) {
  CFTypeRef (*version)(CFStringRef) = (CFTypeRef (*)(CFStringRef))dlsym((void *)-2, "_CFCopySystemVersionDictionaryValue");
  CFTypeRef build = version ? version(CFSTR("ProductBuildVersion")) : NULL;
  const bool known = build && CFEqual(build, CFSTR("21H461"));
  if (build) CFRelease(build);
  return known;
}

static void watch(void) {
  next_filter = objc_setExceptionPreprocessor(report);
  const bool known = known_system();
  if (known) os_log_set_hook(0, ^(uint8_t type, void *message) { forward(type, message); });
  const bool shown = replace_method("BWMultiStreamCameraSourceNode", "allocateOrReuseBufferPoolsFromSourceNode:", (void *)show_outputs, (void **)&allocate_pools);
  photo_start();
  movie_start();
  link_log("watching CMCapture: system log %s, camera node %s", known ? "yes" : "NO, another version of iPadOS", shown ? "yes" : "NOT found");
}

void watch_start(void) {
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  static bool started;                     // 装两次会把自己当成下一个
  pthread_mutex_lock(&lock);
  if (!started) {
    started = true;
    // 这三项是相机能用所必需的
    metal_start();
    codecs_start();
    encoder_start();
    if (link_info()->log) watch();
  }
  pthread_mutex_unlock(&lock);
}
