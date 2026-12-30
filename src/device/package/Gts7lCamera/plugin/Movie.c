// 录像经过 CMCapture 的三处：麦克风节点（取声音）、声音转换节点（编成 AAC）、文件节点（写进 MOV）。出错时系统会写断言，
// 但一切正常而没有声音、或者声音和画面错开时，它什么也不说。这里在每一处记下数量和时间，只记数字，不记声音和画面。
// 有麦克风时，整个会话改用声音设备的时钟，画面的时间由系统换算过去，所以两者写进文件的时间可以直接相减。
// 声音的时间戳如果比画面晚很多，停止之后系统会一直等到声音的时间追上来。要分清是时间戳错了还是交得晚，就要知道同一时刻请求、拍摄和交付各在什么时候，
// 所以在文件协调节点（声音和画面第一次到一处的地方）也看一眼，全部换算到系统的时钟上，见 show_clocks
#include "Movie.h"
#include "Link.h"
#include "Objc.h"
#include "Values.h"

enum { PICTURE = 'vide', SOUND = 'soun' };

struct track { uint32_t buffers; uint64_t samples, bytes; double first, last, end, widest, trim; };
// first、last：第一份和最后一份的开始时间；end：最后一份的结束时间；widest：相邻两份之间最长隔多久；trim：开头编码器自己垫上的一段。单位都是秒

// 同时可以有几个录像，前一个收尾时后一个也可能已经开始，所以每个节点各记各的。只用来区分，不去访问它。装满之后重用最久没有用过的
enum { NODES = 8 };
struct node { object self; uint64_t used; struct track picture, sound, ended[2]; bool open; };     // open：声音开始了，还没有停；ended：已经停止的画面和声音，等另一个也停了再比较

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;       // 声音和画面从不同的线程来
static struct node files[NODES], converters[NODES];            // 文件节点；声音转换节点（只用 sound，是转换之前的）
static bool shared;                                            // 转换节点现在的数字里，有不止一个文件的声音
static Boolean (*open_microphone)(object, selector, object *);
static void (*convert)(object, selector, CMSampleBufferRef, object);
static void (*write)(object, selector, CMSampleBufferRef, object);
static void (*coordinate)(object, selector, CMSampleBufferRef, object);
static int (*begin)(object, selector, object settings, object video, float rate, const CMTime *stop, const CMTime *after);
static void (*end)(object, selector, int error);
static CMClockRef microphone_clock;                            // 有声音时会话用的时钟
static bool listening;                                         // 麦克风开始了，还没有声音到过协调节点
static struct { double stamp, came; } passed[2];               // 最近到协调节点的一份画面和声音：时间戳（会话的时钟），到的时候（系统的时钟）。came 为 0：还没有

static struct node *node_of(struct node *list, object self) {
  static uint64_t clock;
  struct node *oldest = list;
  for (struct node *n = list; n < list + NODES; n++) {
    if (n->self == self) { n->used = ++clock; return n; }
    if (n->used < oldest->used) oldest = n;
  }
  *oldest = (struct node){.self = self, .used = ++clock};
  return oldest;
}

static bool others_open(const struct node *mine) {
  for (const struct node *n = files; n < files + NODES; n++) if (n != mine && n->open) return true;
  return false;
}
// 文件的声音开始了。没有看到开始的命令时，第一份声音也算
static void open_sound(struct node *n) {
  if (!n->open && others_open(n)) shared = true;
  n->open = true;
}

static double seconds(CMTime t) { return t.timescale ? (double)t.value / t.timescale : 0; }

static void add(struct track *t, CMSampleBufferRef buffer) {
  const double at = seconds(CMSampleBufferGetPresentationTimeStamp(buffer));
  if (!t->buffers++) t->first = at;
  else if (at - t->last > t->widest) t->widest = at - t->last;
  t->last = at;
  t->end = at + seconds(CMSampleBufferGetDuration(buffer));
  t->samples += (uint64_t)CMSampleBufferGetNumSamples(buffer);
  t->bytes += CMSampleBufferGetTotalSampleSize(buffer);
}

static void show_format(const char *what, CMFormatDescriptionRef format) {
  const AudioStreamBasicDescription *a = format && CMFormatDescriptionGetMediaType(format) == SOUND ? CMAudioFormatDescriptionGetStreamBasicDescription(format) : NULL;
  if (!a) { link_log("%s: no sound format", what); return; }
  const uint32_t id = a->format;
  link_log("%s: %c%c%c%c, %u Hz, %u channels, %u bits, %u frames in a packet", what, (char)(id >> 24), (char)(id >> 16), (char)(id >> 8), (char)id, (uint32_t)a->rate,
           a->channels, a->bits, a->packet_frames);
}

static double now(CMClockRef clock) { return seconds(CMClockGetTime(clock)); }
// 会话的时间换算到系统的时钟：加上此刻两者之差。原来的时间戳 = 写出来的 - 现在 + 会话的时钟。
// 麦克风关掉以后会话又用回系统的时钟，所以两秒之内有过声音才用它的
static void show_clocks(const char *what) {
  CMClockRef host = CMClockGetHostTimeClock(), session = host;
  double taken[2], came[2];
  const double at = now(host);
  pthread_mutex_lock(&lock);
  if (microphone_clock && passed[1].came && at - passed[1].came < 2) session = (CMClockRef)CFRetain(microphone_clock);
  for (int i = 0; i < 2; i++) { taken[i] = passed[i].stamp; came[i] = passed[i].came; }
  pthread_mutex_unlock(&lock);
  const double shown = now(session), behind = now(host) - shown;
  if (session != host) CFRelease(session);
  link_log("movie: %s at %.3f s, session clock %.3f s; last picture taken at %.3f s, came at %.3f s; last sound taken at %.3f s, came at %.3f s", what, at, shown,
           came[0] ? taken[0] + behind : 0, came[0], came[1] ? taken[1] + behind : 0, came[1]);
}

static void show_passing(object self, selector name, CMSampleBufferRef buffer, object input) {
  const uint32_t type = (uint32_t)(uintptr_t)send(input, "mediaType");
  // 命令也是一份「样本」，里面一个也没有
  if (buffer && (type == PICTURE || type == SOUND) && CMSampleBufferGetNumSamples(buffer) > 0) {
    const bool is_sound = type == SOUND;
    const double stamp = seconds(CMSampleBufferGetPresentationTimeStamp(buffer)), at = now(CMClockGetHostTimeClock());
    pthread_mutex_lock(&lock);
    passed[is_sound].stamp = stamp;
    passed[is_sound].came = at;
    const bool first = is_sound && listening;
    if (first) listening = false;
    pthread_mutex_unlock(&lock);
    if (first) show_clocks("first sound came");
  }
  coordinate(self, name, buffer, input);
}
static int show_begin(object self, selector name, object settings, object video, float rate, const CMTime *stop, const CMTime *after) {
  show_clocks("recording asked for");
  return begin(self, name, settings, video, rate, stop, after);
}
static void show_stop(object self, selector name, int error) {
  char what[40];
  snprintf(what, sizeof(what), "stop asked for (%d)", error);
  show_clocks(what);
  end(self, name, error);
}

static Boolean show_microphone(object self, selector name, object *error) {
  const Boolean opened = open_microphone(self, name, error);
  CMClockRef clock = opened ? (CMClockRef)send(self, "clock") : NULL, old = NULL;
  if (clock) CFRetain(clock);
  pthread_mutex_lock(&lock);
  if (opened) { old = microphone_clock; microphone_clock = clock; listening = true; }
  pthread_mutex_unlock(&lock);
  if (old) CFRelease(old);
  if (opened) show_format("movie: microphone started", send(send(send(self, "output"), "format"), "formatDescription"));
  else link_log("movie: the microphone did NOT start (%d)", error ? (int)(intptr_t)send(*error, "code") : 0);
  return opened;
}

static void show_plain(object self, selector name, CMSampleBufferRef buffer, object input) {
  if (buffer && CMSampleBufferGetDataBuffer(buffer)) {
    pthread_mutex_lock(&lock);
    struct track *t = &node_of(converters, self)->sound;
    add(t, buffer);
    const bool first = t->buffers == 1;
    pthread_mutex_unlock(&lock);
    if (first) show_format("movie: sound to encode", CMSampleBufferGetFormatDescription(buffer));
  }
  convert(self, name, buffer, input);
}

static void show_end(const char *what, const struct track *t, const char *action) {
  const double length = t->end - t->first;
  link_log("movie: %s until %s: %u buffers, %llu samples, %llu bytes, %.3f s to %.3f s, %u kbit/s, longest step %u ms", what, action, t->buffers, t->samples, t->bytes,
           t->first, t->end, length > 0 ? (uint32_t)((double)t->bytes * 8 / length / 1000) : 0, (uint32_t)(t->widest * 1000 + 0.5));
}

// 开始、停止这些命令也是一份「样本」，只是没有内容，附带一个动作的名称。声音和画面各收到一份
static void show_written(object self, selector name, CMSampleBufferRef buffer, object input) {
  const uint32_t type = (uint32_t)(uintptr_t)send(input, "mediaType");
  if (buffer && (type == PICTURE || type == SOUND)) {
    const bool is_sound = type == SOUND, content = CMSampleBufferGetDataBuffer(buffer) != NULL;
    struct track ended = {0}, both[2] = {{0}}, plain[NODES] = {{0}};
    bool together = false, silent = false;                       // silent：声音开始过，却没有编码输出
    CFTypeRef wanted = content ? NULL : CMGetAttachment(buffer, CFSTR("FileWriterAction"), NULL);
    CFTypeRef trim = content && is_sound ? CMGetAttachment(buffer, CFSTR("TrimDurationAtStart"), NULL) : NULL;
    bool first = false;
    pthread_mutex_lock(&lock);
    struct node *n = node_of(files, self);
    struct track *t = is_sound ? &n->sound : &n->picture;
    if (is_sound && (content || (wanted && CFEqual(wanted, CFSTR("Start"))))) open_sound(n);
    if (content) {
      add(t, buffer);
      first = t->buffers == 1;
      // AAC 开头有一小段是编码器自己垫上的，播放时跳过。所以声音的第一份会比画面早这么多，不算错开
      if (first && trim) t->trim = seconds(CMTimeMakeFromDictionary(trim));
    } else if (wanted && CFEqual(wanted, CFSTR("Start"))) {
      *t = n->ended[is_sound] = (struct track){0};
    } else if (wanted && !CFEqual(wanted, CFSTR("Pause")) && !CFEqual(wanted, CFSTR("Resume"))) {
      ended = *t;
      *t = (struct track){0};
      if (ended.buffers) n->ended[is_sound] = ended;
      if (n->ended[0].buffers && n->ended[1].buffers) { memcpy(both, n->ended, sizeof(both)); memset(n->ended, 0, sizeof(n->ended)); }
      // 转换节点没有自己的开始和停止，也不说声音属于哪个文件。只有这一个录像时就是它的；几个一起时只能给出合计，等都停了才重新算
      // 没有编码输出的也要清空，否则会算到下一次录像里
      if (is_sound) {
        const bool more = others_open(n);
        silent = n->open && !ended.buffers;
        for (int i = 0; (n->open || !more) && i < NODES; i++) {
          plain[i] = converters[i].sound;
          if (!more) converters[i].sound = (struct track){0};
        }
        n->open = false;
        together = shared;
        if (!more) shared = false;
      }
    }
    const double padding = t->trim;
    pthread_mutex_unlock(&lock);
    if (first && is_sound) {
      show_format("movie: first sound written", CMSampleBufferGetFormatDescription(buffer));
      if (trim) link_log("movie: the first %d us of the sound are padding", (int)(padding * 1000000));
    }
    char action[24] = "", what[96];
    if (wanted) {
      text_of(wanted, action, sizeof(action));
      snprintf(what, sizeof(what), "%s reaches the %s of the file", action, is_sound ? "sound" : "picture");
      show_clocks(what);
    }
    if (ended.buffers) show_end(is_sound ? "sound" : "picture", &ended, action);
    if (silent) link_log("movie: NO encoded sound until %s", action);
    snprintf(what, sizeof(what), "sound before encoding%s%s", ended.buffers ? "" : ", nothing encoded,", together ? ", all recordings together," : "");
    for (int i = 0; i < NODES; i++) if (plain[i].buffers) show_end(what, &plain[i], action);
    if (both[0].buffers)
      link_log("movie: the sound starts %d us after the picture and ends %d us after it", (int)((both[1].first + both[1].trim - both[0].first) * 1000000),
               (int)((both[1].end - both[0].end) * 1000000));
  }
  write(self, name, buffer, input);
}

void movie_start(void) {
  if (!link_info()->video) return;
  const bool a = replace_method("BWAudioSourceNode", "start:", (void *)show_microphone, (void **)&open_microphone);
  const bool b = replace_method("BWAudioConverterNode", "renderSampleBuffer:forInput:", (void *)show_plain, (void **)&convert);
  const bool c = replace_method("BWQuickTimeMovieFileSinkNode", "renderSampleBuffer:forInput:", (void *)show_written, (void **)&write);
  const bool d = replace_method("BWFileCoordinatorNode", "renderSampleBuffer:forInput:", (void *)show_passing, (void **)&coordinate);
  const bool e = replace_method("BWFileCoordinatorNode", "startRecordingWithSettings:videoSettings:maxFrameRate:stopAtPTS:startAfterPTS:", (void *)show_begin, (void **)&begin);
  const bool f = replace_method("BWFileCoordinatorNode", "stopRecordingWithErrorCode:", (void *)show_stop, (void **)&end);
  if (!a || !b || !c || !d || !e || !f) link_log("recordings will not be logged completely (%d, %d, %d, %d, %d, %d)", a, b, c, d, e, f);
}
