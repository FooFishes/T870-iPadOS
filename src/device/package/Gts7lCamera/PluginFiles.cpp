// 把相机插件和格式表放进数据分区，再由内核叠加到系统目录上（patches/xnu/camera-plugin.patch）。
//
// 这两个文件随启动镜像一起更新，所以每次开机都与分区里的比较，不同才换。内核按摘要认可插件，被改动过的文件不会被加载。
// 换文件的过程见 Replace.h：失败时原来的文件不变。插件和格式表都核对无误之后才叠加，不会一半新、一半旧
#include "CameraService.h"
#include <pexpert/pexpert.h>
extern "C" {
#include "Replace.h"
#include "Settings.h"
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
extern const uint8_t gts7l_camera_plugin_start[], gts7l_camera_plugin_end[], gts7l_camera_profile_start[], gts7l_camera_profile_end[],
    gts7l_camera_profile720_start[], gts7l_camera_profile720_end[], gts7l_camera_check_start[], gts7l_camera_check_end[];
const char *gts7l_camera_folder(unsigned number, const char **point);
// 改名和删除只有系统调用能做，参数要放在用户的内存里，所以由 patches/xnu/camera-plugin.patch 提供。to 为空表示删除 from
typedef int (*gts7l_move_t)(void *context, const char *from, const char *to);
void gts7l_camera_write(gts7l_move_t move, void *context);
void gts7l_camera_shown(void);
}

namespace {
#define PLUGINS "/System/Library/MediaCapture"
#define PROFILES "/System/Library/PrivateFrameworks/CMCapture.framework/J120"
struct File { const char *path, *shown; const uint8_t *start, *end; };     // shown：叠加之后系统从哪里读它
const char profile[] = "/private/var/ngpu/camera/profile/AVCaptureSession.plist", shownProfile[] = PROFILES "/AVCaptureSession.plist";
const File files[] = {
  {"/private/var/ngpu/camera/plugin/H13ISP.mediacapture", PLUGINS "/H13ISP.mediacapture", gts7l_camera_plugin_start, gts7l_camera_plugin_end},
  {profile, shownProfile, gts7l_camera_profile_start, gts7l_camera_profile_end},
  {profile, shownProfile, gts7l_camera_profile720_start, gts7l_camera_profile720_end},
  {"/private/var/ngpu/camera/check/sleepd", nullptr, gts7l_camera_check_start, gts7l_camera_check_end},
};
// CMCapture 把相机列表存在这里，只要系统版本不变就一直用旧的，里面没有我们的相机。换成空表，它会重新生成
const char cache[] = "/private/var/mobile/Library/Preferences/com.apple.cameracapture.volatile.plist";
// 系统把「有没有相机」的答案也存着，装上相机以前存下的是「没有」，「相机」图标会一直隐藏。第一次有相机时清空一次，系统会重新查询。
// seen 记下已经清过。改了相机的数量或朝向时要换掉里面的内容
const char answers[] = "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist";
const char seen[] = "/private/var/ngpu/camera/seen", seenText[] = "front and rear\n";
// 相机应用拍照时不看镜头提供哪些格式：「设置 > 相机 > 格式」是「高效」时直接要 HEIC，平板上没有它的编码器。
// 所以第一次开机时把这个选项改成「兼容性最佳」（1），照片是 JPEG，录像是 H.264，其他设置不动。
// 只改一次：chosen 记下原来的值，之后用户自己选的不再改回去（settings_apply），那时照片会失败，其他功能不受影响，见 plugin/Codecs.c。
// 应用由此决定格式的地方：CameraUI 的 -[CAMUserPreferences photoEncodingBehavior]。
// 第二项表示「已经为空间视频改成过高效」：没有它时，应用在支持空间视频的机型上会改回去一次
const char settings[] = "/private/var/mobile/Library/Preferences/com.apple.camera.plist";
const char *const choices[] = {"CAMUserPreferenceCaptureEncodingBehavior", "CAMUserPreferenceDidPerformSpatialOverCaptureHighEfficiencyUpgrade"};
const char chosen[] = "/private/var/ngpu/camera/formats";
const char empty[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict/></plist>\n";

unsigned argument(const char *name) {
  unsigned level = 0;
  return PE_parse_boot_argn(name, &level, sizeof(level)) ? level : 0;
}
bool enabled(const char *name) { return argument(name); }

// 测试程序（check/Check.c）排在最后，只在 gts7l-camera-check=1 时使用
constexpr char checkArgument[] = "gts7l-camera-check";

struct Steps { vfs_context_t context; gts7l_move_t move; void *moveContext; };

int fileSize(vnode_t node, vfs_context_t context, uint64_t *size) {
  vnode_attr attributes;
  VATTR_INIT(&attributes);
  VATTR_WANTED(&attributes, va_data_size);
  const int error = vnode_getattr(node, &attributes, context);
  if (error || !VATTR_IS_SUPPORTED(&attributes, va_data_size)) return error ? error : ENOTSUP;
  *size = attributes.va_data_size;
  return 0;
}

int same(void *steps, const char *path, const wanted_file *f) {
  const auto context = static_cast<const Steps *>(steps)->context;
  vnode_t node = nullptr;
  if (const int error = vnode_open(path, FREAD, 0, 0, &node, context)) return error == ENOENT ? static_cast<int>(FILE_DIFFERENT) : error;
  constexpr int piece = 65536;
  uint64_t size = 0;
  int result = fileSize(node, context, &size);
  if (!result && size != f->size) result = FILE_DIFFERENT;
  auto *data = result ? nullptr : static_cast<uint8_t *>(IOMallocData(piece));
  if (!result && !data) result = ENOMEM;
  for (uint64_t at = 0; !result && at < size; at += piece) {
    const int count = static_cast<int>(min(size - at, static_cast<uint64_t>(piece)));
    int left = 0;
    result = vn_rdwr(UIO_READ, node, reinterpret_cast<caddr_t>(data), count, static_cast<off_t>(at), UIO_SYSSPACE, 0, vfs_context_ucred(context), &left, vfs_context_proc(context));
    if (!result && left) result = FILE_DIFFERENT;      // 比它自己报告的短
    if (!result && memcmp(data, f->data + at, static_cast<size_t>(count))) result = FILE_DIFFERENT;
  }
  if (data) IOFreeData(data, piece);
  vnode_close(node, FREAD, context);
  return result;
}

int write(void *steps, const char *path, const wanted_file *f) {
  const auto context = static_cast<const Steps *>(steps)->context;
  vnode_t node = nullptr;
  int error = vnode_open(path, O_CREAT | FWRITE | O_NOFOLLOW, f->mode, 0, &node, context);
  if (error) return error;
  vnode_attr attributes;                               // vnode_open 不理会 O_TRUNC，上次留下的内容要自己清掉
  VATTR_INIT(&attributes);
  VATTR_SET(&attributes, va_data_size, 0);
  VATTR_SET(&attributes, va_uid, f->user);
  VATTR_SET(&attributes, va_gid, f->user);
  VATTR_SET(&attributes, va_mode, f->mode);
  error = vnode_setattr(node, &attributes, context);
  int left = 0;
  if (!error)
    error = vn_rdwr(UIO_WRITE, node, reinterpret_cast<caddr_t>(const_cast<uint8_t *>(f->data)), static_cast<int>(f->size), 0, UIO_SYSSPACE, IO_SYNC,
                    vfs_context_ucred(context), &left, vfs_context_proc(context));
  const int closed = vnode_close(node, FWRITE, context);
  return error ? error : left ? EIO : closed;
}

int moveFile(void *steps, const char *from, const char *to) { const auto *s = static_cast<const Steps *>(steps); return s->move(s->moveContext, from, to); }
int removeFile(void *steps, const char *path) { return moveFile(steps, path, nullptr); }

int replace(Steps *steps, const char *path, const uint8_t *data, size_t size, uint16_t mode, uint32_t user) {
  const file_steps all = {steps, same, write, moveFile, removeFile};
  const wanted_file f = {path, data, size, mode, user};
  return file_replace(&all, &f);
}

// 整个文件读进 data，最多 room 字节
int readAll(const char *path, vfs_context_t context, uint8_t *data, size_t room, size_t *size) {
  vnode_t node = nullptr;
  int error = vnode_open(path, FREAD, 0, 0, &node, context);
  if (error) return error;
  uint64_t stored = 0;
  int left = 0;
  error = fileSize(node, context, &stored);
  if (!error && stored > room) error = EFBIG;
  if (!error) error = vn_rdwr(UIO_READ, node, reinterpret_cast<caddr_t>(data), static_cast<int>(stored), 0, UIO_SYSSPACE, 0, vfs_context_ucred(context), &left, vfs_context_proc(context));
  if (!error && left) error = EIO;
  vnode_close(node, FREAD, context);
  *size = static_cast<size_t>(stored);
  return error;
}

int saveRecord(void *steps, const char *text, size_t size) {
  const int result = replace(static_cast<Steps *>(steps), chosen, reinterpret_cast<const uint8_t *>(text), size, 0644, 0);
  return result > 0 ? result : 0;
}
int saveSettings(void *steps, const uint8_t *data, size_t size) {
  const int result = replace(static_cast<Steps *>(steps), settings, data, size, 0600, 501);
  return result > 0 ? result : 0;
}

// 返回之后照片能不能用 JPEG。先后次序和中途断电时怎么办见 Settings.h
bool choose_formats(Steps *steps) {
  // most：不改动更大的文件。改动之后的也不能超过它，否则下次开机就不认自己写的文件了。room：每改一项，文件最多变成原来的几倍，见 Settings.c
  constexpr size_t most = 256 * 1024, room = 8 * most + 1024;
  // 相机还没有打开过时没有这个文件，从空的字典开始
  static const uint8_t none[] = {'b', 'p', 'l', 'i', 's', 't', '0', '0', 0xd0, 8, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1,
                                 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9};
  auto *data = static_cast<uint8_t *>(IOMallocData(room));
  if (!data) { LOG("camera formats: no memory, NOT changed"); return false; }
  uint8_t record[SETTINGS_RECORD] = {};
  settings_job job = {{choices[0], choices[1]}, 1, data, 0, room, most};
  int error = readAll(settings, steps->context, data, most, &job.size);
  if (error == ENOENT) { memcpy(data, none, job.size = sizeof(none)); error = 0; }
  job.record = reinterpret_cast<const char *>(record);
  job.record_error = readAll(chosen, steps->context, record, sizeof(record), &job.record_size);
  if (job.record_error == EFBIG) job.record_error = 0, job.record_size = 0;        // 有记录，只是看不懂，见 settings_record_read
  if (error) LOG("camera formats: the settings cannot be read (%d), left alone this time", error);
  else {
    const settings_steps all = {steps, saveRecord, saveSettings};
    const settings_step step = settings_apply(&all, &job);
    char now[2][40];
    for (int i = 0; i < SETTINGS_KEYS; i++) settings_text(&job.now[i], now[i]);
    const char *what = step == SETTINGS_KEEP ? "already JPEG and H.264" : step == SETTINGS_CHANGED ? "set to JPEG and H.264" : step == SETTINGS_CHOSEN ? "the user chose another, photos will FAIL until it is Most Compatible again" :
                       step == SETTINGS_WAIT ? "the record cannot be read, left alone this time" : step == SETTINGS_LEFT ? "a value that cannot be recorded, left alone" : "NOT changed, the next start tries again";
    LOG("camera formats: %s (%d), before %s, upgrade before %s", what, step == SETTINGS_WAIT ? job.record_error : job.error, now[0], now[1]);
    if (job.unfinished) LOG("camera formats: the record is NOT finished (%d), the next start does it", job.unfinished);
  }
  IOFreeData(data, room);
  return !error && job.on;
}

const char *outcome(int result) { return result == FILE_REPLACED ? "written" : result ? "FAILED" : "unchanged"; }
bool camera, check;                                    // 插件和格式表、测试程序是否都已核对无误，可以叠加
uint32_t parts;                                        // enum camera_part
bool used(const File &f) { return f.start != (argument("gts7l-camera-video") == 1 ? gts7l_camera_profile_start : gts7l_camera_profile720_start); }
}  // namespace

// 需要的文件夹。内容写好并核对之后，point 是要叠加到的系统目录；其他时候为空
extern "C" const char *gts7l_camera_folder(unsigned number, const char **point) {
  static const char *const folders[][2] = {
    {"/private/var/ngpu", nullptr},
    {"/private/var/ngpu/camera", nullptr},
    {"/private/var/ngpu/camera/plugin", PLUGINS},
    {"/private/var/ngpu/camera/profile", PROFILES},
    {"/private/var/ngpu/camera/check", "/System/Library/PrivateFrameworks/SleepDaemon.framework"},
  };
  constexpr unsigned count = sizeof(folders) / sizeof(*folders);
  if (number >= count || !enabled("gts7l-camera") || (number == count - 1 && !enabled(checkArgument))) return nullptr;
  *point = (number == count - 1 ? check : camera) ? folders[number][1] : nullptr;
  return folders[number][0];
}

extern "C" void gts7l_camera_write(gts7l_move_t move, void *moveContext) {
  Steps steps = {vfs_context_kernel(), move, moveContext};
  // 两份格式表只写一份（used）。应用按「1080p」录像，第二份把它换成 720p30
  bool complete = true;
  for (const File &f : files) {
    const bool isCheck = f.start == gts7l_camera_check_start;
    if (!used(f) || (isCheck && !enabled(checkArgument))) continue;
    const int result = f.start == f.end ? ENOENT : replace(&steps, f.path, f.start, static_cast<size_t>(f.end - f.start), 0755, 0);
    LOG("%s: %s (%d)", f.path, outcome(result), result);
    if (isCheck) check = result <= 0; else complete &= result <= 0;
  }
  camera = complete;
  if (!camera) { LOG("the plug-in is NOT complete, iPadOS gets no camera"); return; }

  const auto *text = reinterpret_cast<const uint8_t *>(empty), *mark = reinterpret_cast<const uint8_t *>(seenText);
  int result = replace(&steps, cache, text, sizeof(empty) - 1, 0600, 501);
  LOG("camera list %s (%d)", result > 0 ? "NOT reset" : "reset", result);
  if (choose_formats(&steps)) parts |= CAMERA_PART_JPEG;

  // 先清空，成功之后才写记号。反过来的话，清空失败时下次开机会以为已经清过，「相机」图标就一直不出现
  const wanted_file seenFile = {seen, mark, sizeof(seenText) - 1, 0644, 0};
  if (!same(&steps, seen, &seenFile)) return;
  vnode_t node = nullptr;
  const int missing = vnode_open(answers, FREAD, 0, 0, &node, steps.context);        // 新的数据分区上还没有这个文件，不用清
  if (!missing) vnode_close(node, FREAD, steps.context);
  result = missing == ENOENT ? static_cast<int>(FILE_UNCHANGED) : missing ? missing : replace(&steps, answers, text, sizeof(empty) - 1, 0644, 501);
  const int marked = result > 0 ? result : replace(&steps, seen, mark, sizeof(seenText) - 1, 0644, 0);
  LOG("stored device answers %s (%d), mark %s (%d)", result > 0 ? "NOT reset, next start tries again" : missing ? "not there yet" : "reset", result, marked > 0 ? "NOT written" : "written", marked);
}

// 系统按叠加之后的路径读到的是不是我们的文件
static int lookShown(const File &f, unsigned tries) {
  Steps steps = {vfs_context_kernel(), nullptr, nullptr};
  const file_steps reading = {&steps, same, nullptr, nullptr, nullptr};
  const wanted_file wanted = {f.shown, f.start, static_cast<size_t>(f.end - f.start), 0755, 0};
  const int result = file_check(&reading, &wanted, tries, [] { IOSleep(20); });
  LOG("%s: %s (%d)", f.shown, !result ? "ours" : result == FILE_DIFFERENT ? "NOT ours" : "CANNOT be read, treated as not ours until the plug-in asks again", result);
  return result;
}
// 读不出来还不是结论，所以留着，插件每次来问（打开设备、发现还没有就绪）时再读一次；内容不同就是结论，不再读
static void lookProfile(unsigned tries) {
  for (const File &f : files) {
    if (f.path != profile || !used(f)) continue;
    const int result = lookShown(f, tries);
    if (!result) parts |= CAMERA_PART_FORMATS;
    camera_set_parts(parts, result > 0 ? [] { lookProfile(1); } : static_cast<void (*)()>(nullptr));
  }
}

// 叠加之后调用。叠加可能只成功一半，那时系统看到的格式表里没有我们的镜头，所以照系统的路径读回来核对。
// 读不出来时隔一会儿再试；还读不出来就不能说它是我们的，系统按别的表认镜头时，应用只会一直等
extern "C" void gts7l_camera_shown(void) {
  if (!camera) return;
  for (const File &f : files) if (f.shown && f.path != profile) lookShown(f, 5);
  lookProfile(5);
}
