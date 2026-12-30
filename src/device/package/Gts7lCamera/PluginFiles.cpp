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
}

namespace {
struct File { const char *path; const uint8_t *start, *end; };
const char profile[] = "/private/var/ngpu/camera/profile/AVCaptureSession.plist";
const File files[] = {
  {"/private/var/ngpu/camera/plugin/H13ISP.mediacapture", gts7l_camera_plugin_start, gts7l_camera_plugin_end},
  {profile, gts7l_camera_profile_start, gts7l_camera_profile_end},
  {profile, gts7l_camera_profile720_start, gts7l_camera_profile720_end},
  {"/private/var/ngpu/camera/check/sleepd", gts7l_camera_check_start, gts7l_camera_check_end},
};
// CMCapture 把相机列表存在这里，只要系统版本不变就一直用旧的，里面没有我们的相机。换成空表，它会重新生成
const char cache[] = "/private/var/mobile/Library/Preferences/com.apple.cameracapture.volatile.plist";
// 系统把「有没有相机」的答案也存着，装上相机以前存下的是「没有」，「相机」图标会一直隐藏。第一次有相机时清空一次，系统会重新查询。
// seen 记下已经清过。改了相机的数量或朝向时要换掉里面的内容
const char answers[] = "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist";
const char seen[] = "/private/var/ngpu/camera/seen", seenText[] = "front and rear\n";
// 相机应用拍照时不看镜头提供哪些格式：「设置 > 相机 > 格式」是「高效」时直接要 HEIC。插件已经去掉了 HEIC（plugin/Codecs.c），
// 于是应用按快门时抛出异常退出。所以开机时把这个选项改成「兼容性最佳」（1），照片是 JPEG，录像是 H.264，其他设置不动。
// 应用由此决定格式的地方：CameraUI 的 -[CAMUserPreferences photoEncodingBehavior]。
// 第二项表示「已经为空间视频改成过高效」：没有它时，应用在支持空间视频的机型上会改回去一次
const char settings[] = "/private/var/mobile/Library/Preferences/com.apple.camera.plist";
const char *const choices[] = {"CAMUserPreferenceCaptureEncodingBehavior", "CAMUserPreferenceDidPerformSpatialOverCaptureHighEfficiencyUpgrade"};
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
    if (!result && left) result = EIO;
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

// 返回值与 file_replace 相同
int choose_formats(Steps *steps) {
  const auto context = steps->context;
  // most：不改动更大的文件。改动之后的也不能超过它，否则下次开机就不认自己写的文件了。room：每改一项，文件最多变成原来的几倍，见 Settings.c
  constexpr size_t most = 256 * 1024, room = 8 * most + 1024;
  // 相机还没有打开过时没有这个文件，从空的字典开始
  static const uint8_t none[] = {'b', 'p', 'l', 'i', 's', 't', '0', '0', 0xd0, 8, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1,
                                 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9};
  vnode_t node = nullptr;
  int error = vnode_open(settings, FREAD, 0, 0, &node, context);
  if (error && error != ENOENT) return error;
  auto *data = static_cast<uint8_t *>(IOMallocData(room));
  size_t size = sizeof(none);
  if (!data) error = ENOMEM;
  else if (error) { memcpy(data, none, size); error = 0; }
  else {
    uint64_t stored = 0;
    error = fileSize(node, context, &stored);
    if (!error && stored > most) error = EFBIG;
    if (!error) {
      int left = 0;
      size = static_cast<size_t>(stored);
      error = vn_rdwr(UIO_READ, node, reinterpret_cast<caddr_t>(data), static_cast<int>(size), 0, UIO_SYSSPACE, 0, vfs_context_ucred(context), &left,
                      vfs_context_proc(context));
      if (!error && left) error = EIO;
    }
  }
  if (node) vnode_close(node, FREAD, context);
  size_t changed = error ? 0 : size;
  for (const char *key : choices) if (changed) changed = settings_put(data, changed, room, key, 1);
  // 写之前再读一遍：每一项都要能找到，而且已经是要的值，再改也不会变
  for (const char *key : choices) if (changed && settings_put(data, changed, room, key, 1) != changed) changed = 0;
  if (!error) error = !changed ? EFTYPE : changed > most ? EFBIG : changed == size ? static_cast<int>(FILE_UNCHANGED) : replace(steps, settings, data, changed, 0600, 501);
  if (data) IOFreeData(data, room);
  return error;
}

const char *outcome(int result) { return result == FILE_REPLACED ? "written" : result ? "FAILED" : "unchanged"; }
bool camera, check;                                    // 插件和格式表、测试程序是否都已核对无误，可以叠加
}  // namespace

// 需要的文件夹。内容写好并核对之后，point 是要叠加到的系统目录；其他时候为空
extern "C" const char *gts7l_camera_folder(unsigned number, const char **point) {
  static const char *const folders[][2] = {
    {"/private/var/ngpu", nullptr},
    {"/private/var/ngpu/camera", nullptr},
    {"/private/var/ngpu/camera/plugin", "/System/Library/MediaCapture"},
    {"/private/var/ngpu/camera/profile", "/System/Library/PrivateFrameworks/CMCapture.framework/J120"},
    {"/private/var/ngpu/camera/check", "/System/Library/PrivateFrameworks/SleepDaemon.framework"},
  };
  constexpr unsigned count = sizeof(folders) / sizeof(*folders);
  if (number >= count || !enabled("gts7l-camera") || (number == count - 1 && !enabled(checkArgument))) return nullptr;
  *point = (number == count - 1 ? check : camera) ? folders[number][1] : nullptr;
  return folders[number][0];
}

extern "C" void gts7l_camera_write(gts7l_move_t move, void *moveContext) {
  Steps steps = {vfs_context_kernel(), move, moveContext};
  // 两份格式表只写一份。应用按「1080p」录像，第二份把它换成 720p30
  const uint8_t *unused = argument("gts7l-camera-video") == 1 ? gts7l_camera_profile_start : gts7l_camera_profile720_start;
  bool complete = true;
  for (const File &f : files) {
    const bool isCheck = f.start == gts7l_camera_check_start;
    if (f.start == unused || (isCheck && !enabled(checkArgument))) continue;
    const int result = f.start == f.end ? ENOENT : replace(&steps, f.path, f.start, static_cast<size_t>(f.end - f.start), 0755, 0);
    LOG("%s: %s (%d)", f.path, outcome(result), result);
    if (isCheck) check = result <= 0; else complete &= result <= 0;
  }
  camera = complete;
  if (!camera) { LOG("the plug-in is NOT complete, iPadOS gets no camera"); return; }

  const auto *text = reinterpret_cast<const uint8_t *>(empty), *mark = reinterpret_cast<const uint8_t *>(seenText);
  int result = replace(&steps, cache, text, sizeof(empty) - 1, 0600, 501);
  LOG("camera list %s (%d)", result > 0 ? "NOT reset" : "reset", result);
  result = choose_formats(&steps);
  LOG("camera formats: %s (%d)", result > 0 ? "NOT changed, photos will fail" : result ? "set to JPEG and H.264" : "already JPEG and H.264", result);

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
