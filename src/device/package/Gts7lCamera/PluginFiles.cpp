// 把相机插件和格式表放进数据分区，再由内核叠加到系统目录上（patches/xnu/camera-plugin.patch）。
//
// 这两个文件随启动镜像一起更新，所以每次开机都与分区里的比较，不同才写。内核按摘要认可插件，被改动过的文件不会被加载
#include "CameraService.h"
#include <pexpert/pexpert.h>
extern "C" {
#include "Settings.h"
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
extern const uint8_t gts7l_camera_plugin_start[], gts7l_camera_plugin_end[], gts7l_camera_profile_start[], gts7l_camera_profile_end[],
    gts7l_camera_profile720_start[], gts7l_camera_profile720_end[], gts7l_camera_check_start[], gts7l_camera_check_end[];
const char *gts7l_camera_folder(unsigned number, const char **point);
void gts7l_camera_write(void);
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

bool same(vnode_t node, const File &f, vfs_context_t context) {
  vnode_attr attributes;
  VATTR_INIT(&attributes);
  VATTR_WANTED(&attributes, va_data_size);
  const uint64_t size = static_cast<uint64_t>(f.end - f.start);
  if (vnode_getattr(node, &attributes, context) || !VATTR_IS_SUPPORTED(&attributes, va_data_size) || attributes.va_data_size != size) return false;
  constexpr int piece = 65536;
  auto *data = static_cast<uint8_t *>(IOMallocData(piece));
  bool equal = data;
  for (uint64_t at = 0; equal && at < size; at += piece) {
    const int count = static_cast<int>(min(size - at, static_cast<uint64_t>(piece)));
    int left = 0;
    equal = !vn_rdwr(UIO_READ, node, reinterpret_cast<caddr_t>(data), count, static_cast<off_t>(at), UIO_SYSSPACE, 0, vfs_context_ucred(context), &left,
                     vfs_context_proc(context)) && !left && !memcmp(data, f.start + at, static_cast<size_t>(count));
  }
  if (data) IOFreeData(data, piece);
  return equal;
}

int write(const File &f, mode_t mode, uid_t user, vfs_context_t context) {
  vnode_t node = nullptr;
  if (!vnode_open(f.path, FREAD, 0, 0, &node, context)) {
    const bool equal = same(node, f, context);
    vnode_close(node, FREAD, context);
    if (equal) return 0;
  }
  int error = vnode_open(f.path, O_CREAT | O_TRUNC | FWRITE | O_NOFOLLOW, mode, 0, &node, context);
  if (error) return error;
  const int size = static_cast<int>(f.end - f.start);
  int left = 0;
  error = vn_rdwr(UIO_WRITE, node, reinterpret_cast<caddr_t>(const_cast<uint8_t *>(f.start)), size, 0, UIO_SYSSPACE, IO_SYNC, vfs_context_ucred(context), &left,
                  vfs_context_proc(context));
  if (!error && user) {
    vnode_attr attributes;
    VATTR_INIT(&attributes);
    VATTR_SET(&attributes, va_uid, user);
    VATTR_SET(&attributes, va_gid, user);
    error = vnode_setattr(node, &attributes, context);
  }
  const int closed = vnode_close(node, FWRITE, context);
  return error ? error : left ? EIO : closed ? closed : -1;       // -1：写过
}

// 返回 0 表示本来就对，-1 表示写过，其余是错误码
int choose_formats(vfs_context_t context) {
  constexpr size_t most = 65536, room = 8 * most + 1024;            // 每改一项，文件最多变成原来的几倍，见 Settings.c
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
    vnode_attr attributes;
    VATTR_INIT(&attributes);
    VATTR_WANTED(&attributes, va_data_size);
    error = vnode_getattr(node, &attributes, context);
    if (!error && (!VATTR_IS_SUPPORTED(&attributes, va_data_size) || attributes.va_data_size > most)) error = EFBIG;
    if (!error) {
      int left = 0;
      size = static_cast<size_t>(attributes.va_data_size);
      error = vn_rdwr(UIO_READ, node, reinterpret_cast<caddr_t>(data), static_cast<int>(size), 0, UIO_SYSSPACE, 0, vfs_context_ucred(context), &left,
                      vfs_context_proc(context));
      if (!error && left) error = EIO;
    }
  }
  if (node) vnode_close(node, FREAD, context);
  size_t changed = error ? 0 : size;
  for (const char *key : choices) if (changed) changed = settings_put(data, changed, room, key, 1);
  if (!error) error = !changed ? EFTYPE : changed == size ? 0 : write({settings, data, data + changed}, 0600, 501, context);
  if (data) IOFreeData(data, room);
  return error;
}
}  // namespace

// 需要的文件夹。point 不为空时，内容写好之后叠加到系统的这个目录上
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
  *point = folders[number][1];
  return folders[number][0];
}

extern "C" void gts7l_camera_write(void) {
  vfs_context_t context = vfs_context_kernel();
  // 两份格式表只写一份。应用按「1080p」录像，第二份把它换成 720p30
  const uint8_t *unused = argument("gts7l-camera-video") == 1 ? gts7l_camera_profile_start : gts7l_camera_profile720_start;
  for (const File &f : files) {
    if (f.start == unused || (f.start == gts7l_camera_check_start && !enabled(checkArgument))) continue;
    const int error = f.start == f.end ? ENOENT : write(f, 0755, 0, context);
    LOG("%s: %s (%d)", f.path, error < 0 ? "written" : error ? "failed" : "unchanged", error);
  }
  const auto *text = reinterpret_cast<const uint8_t *>(empty), *mark = reinterpret_cast<const uint8_t *>(seenText);
  int error = write({cache, text, text + sizeof(empty) - 1}, 0600, 501, context);
  LOG("camera list %s (%d)", error > 0 ? "not reset" : "reset", error);
  error = choose_formats(context);
  LOG("camera formats: %s (%d)", error > 0 ? "NOT changed, photos will fail" : error ? "set to JPEG and H.264" : "already JPEG and H.264", error);
  vnode_t node = nullptr;
  const bool stored = !vnode_open(answers, FREAD, 0, 0, &node, context);       // 新的数据分区上还没有这个文件，不用清
  if (stored) vnode_close(node, FREAD, context);
  if (write({seen, mark, mark + sizeof(seenText) - 1}, 0644, 0, context) != -1 || !stored) return;
  error = write({answers, text, text + sizeof(empty) - 1}, 0644, 501, context);
  LOG("stored device answers %s (%d)", error > 0 ? "not reset" : "reset", error);
}
