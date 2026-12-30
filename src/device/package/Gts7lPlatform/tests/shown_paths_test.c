// 把一个文件夹显示在别处，并让里面的文件按编号查到的也是那里（data-volume.patch 和 shown-file-paths.patch）。
// run.sh 从补丁里取出这几个函数的原文，在这里和假的内核接口一起编译。
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; fprintf(stdout, "失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

enum { MNT_RDONLY = 1, MNT_UNION = 32, MAXPATHLEN = 1024, ZV_NAMEI = 0 };
#define NULLVP ((vnode_t)0)
typedef int proc_t;
typedef int vfs_context_t;
typedef uint64_t user_addr_t;
struct vfsstatfs { struct { int val[2]; } f_fsid; char f_mntonname[64]; };
struct mount { struct vfsstatfs stat; int flags; };
struct vnode { struct mount *mount; uint64_t number; };
typedef struct mount *mount_t;
typedef struct vnode *vnode_t;
struct mount_args { user_addr_t type, path, data; int flags; };
struct vnode_attr { uint64_t va_fileid; int wanted; };
#define VATTR_INIT(a) memset(a, 0, sizeof *(a))
#define VATTR_WANTED(a, field) ((a)->wanted = 1)

// 系统卷（只读，编号 0x100）和数据卷（可写，编号 0x200）里的文件夹
static struct mount system_volume = {{{{0x100}}, "/"}, MNT_RDONLY}, data_volume = {{{{0x200}}, "/private/var"}, 0};
static const struct { const char *path; struct vnode node; } folders[] = {
    {"/private/var/staged_system_apps", {&system_volume, 501}}, {"/private/var/empty", {&system_volume, 502}},
    {"/private/var/ngpu/addons", {&data_volume, 503}}, {"/a", {&system_volume, 504}},
    {"/private/var/staged_system_apps_2", {&system_volume, 505}}, {"/private/var/long/enough/3", {&system_volume, 506}},
    {"/private/var/long/enough/4", {&system_volume, 507}}, {"/private/var/long/enough/5", {&system_volume, 508}},
};
static struct { char point[64]; struct mount mount; struct vnode node; } shown[16];
static int shown_count, held;
static int mount_error, point_error, attribute_error, number_error;   // 让这一步失败
static char user_memory[1024], output[8192];

static void log_line(const char *format, ...) {
    const size_t used = strlen(output);
    va_list list;
    va_start(list, format);
    vsnprintf(output + used, sizeof output - used, format, list);
    va_end(list);
}
static vfs_context_t vfs_context_current(void) { return 0; }
static mount_t vnode_mount(vnode_t v) { return v->mount; }
static int vfs_flags(mount_t m) { return m->flags; }
static struct vfsstatfs *vfs_statfs(mount_t m) { return &m->stat; }
static void vnode_put(vnode_t v) { (void)v; held--; }
static int vnode_lookup(const char *path, int flags, vnode_t *found, vfs_context_t context) {
    (void)flags; (void)context;
    for (int i = shown_count; i-- > 0;) {
        if (strcmp(shown[i].point, path)) continue;
        if (point_error) return point_error;
        *found = &shown[i].node;
        held++;
        return 0;
    }
    for (unsigned i = 0; i < sizeof folders / sizeof *folders; i++) {
        if (!strcmp(folders[i].path, path)) { *found = (vnode_t)&folders[i].node; held++; return 0; }
    }
    return ENOENT;
}
static inline int vnode_getattr(vnode_t v, struct vnode_attr *a, vfs_context_t context) { (void)context; a->va_fileid = v->number; return attribute_error; }
static int copyout(const void *from, user_addr_t to, size_t size) { CHECK(to + size <= sizeof user_memory); memcpy(user_memory + to, from, size); return 0; }
static int mount(proc_t p, struct mount_args *request, int32_t *result) {
    (void)p; (void)result;
    CHECK(!strcmp(user_memory + request->type, "bindfs") && (request->flags & MNT_RDONLY));
    if (mount_error) return mount_error;
    // bindfs 有自己的卷编号，它的根总是报告编号 2
    snprintf(shown[shown_count].point, sizeof shown->point, "%s", user_memory + request->path);
    shown[shown_count].mount = (struct mount){.stat = {.f_fsid = {{0x900 + shown_count}}}, .flags = MNT_RDONLY};
    shown[shown_count].node = (struct vnode){&shown[shown_count].mount, 2};
    shown_count++;
    return 0;
}
static char name_buffer[MAXPATHLEN];
static inline char *zalloc(int zone) { (void)zone; held++; return name_buffer; }
static inline void zfree(int zone, char *path) { (void)zone; (void)path; held--; }
volatile int native_bindfs_boot_mount;
int fsgetpath_internal(vfs_context_t, int, uint64_t, size_t, char *, uint32_t, int *);
void gts7l_shown_check(void);

#define printf log_line
#include "shown.inc"
#include "show.inc"
#undef printf

// 真正的函数在最后调用 gts7l_shown_path，见 shown-file-paths.patch 的第二段
int fsgetpath_internal(vfs_context_t context, int volume, uint64_t number, size_t size, char *path, uint32_t options, int *length) {
    (void)context; (void)options;
    if (number_error) return number_error;
    for (unsigned i = 0; i < sizeof folders / sizeof *folders; i++) {
        if (folders[i].node.mount->stat.f_fsid.val[0] != volume || folders[i].node.number != number) continue;
        *length = snprintf(path, size, "%s", folders[i].path) + 1;
        gts7l_shown_path(path, length);
        return 0;
    }
    return ENOENT;
}

static void reset(void) {
    memset(gts7l_shown, 0, sizeof gts7l_shown);
    shown_count = 0;
    output[0] = 0;
}
static const char *show(bool merge, const char *what, const char *source, const char *point) {
    output[0] = 0;
    gts7l_show(0, 0, merge, what, source, point);
    CHECK(!native_bindfs_boot_mount && held == 0);
    return output;
}
static const char *check(void) {
    output[0] = 0;
    gts7l_shown_check();
    CHECK(held == 0);
    return output;
}
static bool becomes(const char *path, const char *wanted) {
    char buffer[MAXPATHLEN];
    int length = snprintf(buffer, sizeof buffer, "%s", path) + 1;
    gts7l_shown_path(buffer, &length);
    return !strcmp(buffer, wanted) && length == (int)strlen(wanted) + 1;
}
#define HAS(text, part) CHECK(strstr(text, part) != NULL)
#define APPS "/private/var/staged_system_apps"

int main(void) {
    char wanted[128];
    // 平时：显示、登记都成功，两种查法都对
    const char *log = show(true, "apps", APPS, "/Applications");
    HAS(log, "gts7l: apps in /Applications: paths recorded (0)\n");
    HAS(log, "gts7l: apps in /Applications: shown (0)\n");
    CHECK(shown[0].mount.stat.f_fsid.val[0] == 0x100);
    CHECK(becomes(APPS, "/Applications") && becomes(APPS "/Notes.app/Notes", "/Applications/Notes.app/Notes"));
    CHECK(becomes(APPS "_2/Notes.app", APPS "_2/Notes.app") && becomes("/private/var", "/private/var"));
    // 遮住原来内容的空文件夹和可写卷里的文件夹不需要登记，也不能报告成问题
    log = show(false, "stand-ins", "/private/var/empty", "/System/Library/AppPlaceholders");
    CHECK(!strstr(log, "path") && strstr(log, "gts7l: stand-ins in /System/Library/AppPlaceholders: shown (0)\n"));
    log = show(true, "plugins", "/private/var/ngpu/addons", "/System/Library/Extensions");
    CHECK(!strstr(log, "path") && strstr(log, "shown (0)\n") && shown[2].mount.stat.f_fsid.val[0] == 0x902);
    log = check();
    CHECK(!strcmp(log, "gts7l: check /Applications: by number correct (0), by path correct (0)\n"));

    // 按编号查不到、查到别处，或者那个位置不属于这个卷，自检都要发现
    number_error = ENOTSUP;
    snprintf(wanted, sizeof wanted, "by number failed (%d), by path correct (0)", ENOTSUP);
    HAS(check(), wanted);
    number_error = 0;
    gts7l_shown[0].source = "/elsewhere";
    snprintf(wanted, sizeof wanted, "by number failed (%d), by path correct (0)", ESTALE);
    HAS(check(), wanted);
    gts7l_shown[0].source = APPS;
    shown[0].mount.stat.f_fsid.val[0] = 0x900;
    snprintf(wanted, sizeof wanted, "by number correct (0), by path failed (%d)", ESTALE);
    HAS(check(), wanted);

    // 没有显示成功：只报告这一件事，也不登记
    reset();
    mount_error = EPERM;
    snprintf(wanted, sizeof wanted, "gts7l: apps in /Applications: failed (%d)\n", EPERM);
    CHECK(!strcmp(show(true, "apps", APPS, "/Applications"), wanted));
    mount_error = 0;
    CHECK(becomes(APPS, APPS) && !*check());

    // 显示成功而登记没有成功：两个结果分开写，不能把显示说成失败
#define SHOWN_ONLY(error, what, source, point) do { \
        log = show(true, what, source, point); \
        HAS(log, "gts7l: " what " in " point ": shown (0)\n"); \
        snprintf(wanted, sizeof wanted, "gts7l: " what " in " point ": paths not recorded (%d)\n", error); \
        HAS(log, wanted); } while (0)
    point_error = EIO;
    SHOWN_ONLY(EIO, "apps", APPS, "/Applications");
    point_error = 0;
    attribute_error = EACCES;
    SHOWN_ONLY(EACCES, "apps", APPS, "/Applications");
    attribute_error = 0;
    SHOWN_ONLY(ENAMETOOLONG, "short", "/a", "/longer");
    CHECK(becomes(APPS, APPS) && becomes("/a/b", "/a/b") && !*check());
    // 只有四个位置
    show(true, "1", APPS, "/1");
    show(true, "2", APPS "_2", "/2");
    show(true, "3", "/private/var/long/enough/3", "/3");
    show(true, "4", "/private/var/long/enough/4", "/4");
    SHOWN_ONLY(ENOSPC, "5", "/private/var/long/enough/5", "/5");
    CHECK(becomes("/private/var/long/enough/4/x", "/4/x") && becomes("/private/var/long/enough/5/x", "/private/var/long/enough/5/x"));
    fprintf(stdout, "shown_paths：%d 项检查，%d 项失败\n", checks, failures);
    return failures != 0;
}
