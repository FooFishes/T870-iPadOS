// import_file.c 的主机测试，由 run.sh 编译运行。各种失败之后，原来的同名文件都要完整，也不能留下别的文件。
// 写入、读取和改名的错误由这里的 write、read、fsync、rename 模拟（run.sh 用链接器的 --wrap 换上）。
#include "../Installer/import_file.h"
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

enum { SIZE = 700001 };
static int write_fails_at, read_fails_at, sync_error, rename_error, corrupt_at, short_reads;   // 第几次调用出错，0 是不出错
static int writes, reads;
static struct import_task *cancel_at_sync, *cancel_at_rename;   // 用户在这一刻按了取消
static enum import_step seen;                                   // 那次取消的结果
ssize_t __real_write(int, const void *, size_t);
ssize_t __real_read(int, void *, size_t);
int __real_fsync(int);
int __real_rename(const char *, const char *);

ssize_t __wrap_write(int file, const void *data, size_t size) {
    writes++;
    if (write_fails_at == writes) {
        if (size > 5000) return __real_write(file, data, 5000);   // 先写进一部分，下一次才报告没有空间
        errno = ENOSPC;
        return -1;
    }
    if (write_fails_at && writes > write_fails_at) { errno = ENOSPC; return -1; }
    if (corrupt_at == writes) {
        char *copy = malloc(size);
        memcpy(copy, data, size);
        copy[size / 2] ^= 1;
        const ssize_t n = __real_write(file, copy, size);
        free(copy);
        return n;
    }
    return __real_write(file, data, size);
}
ssize_t __wrap_read(int file, void *data, size_t size) {
    if (++reads == read_fails_at) { errno = EIO; return -1; }
    if (short_reads && reads % 3 == 0) { errno = EINTR; return -1; }
    return __real_read(file, data, short_reads && size > 777 ? 777 : size);
}
int __wrap_fsync(int file) {
    if (cancel_at_sync) seen = import_cancel(cancel_at_sync);
    if (sync_error) { errno = sync_error; return -1; }
    return __real_fsync(file);
}

int __wrap_rename(const char *from, const char *to) {
    if (cancel_at_rename) seen = import_cancel(cancel_at_rename);
    if (rename_error) { errno = rename_error; return -1; }
    return __real_rename(from, to);
}

static char folder[256], source[256], target[256];
static uint8_t wanted[SIZE];

static void put(const char *path, const void *data, size_t size) {
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(data, 1, size, f) != size || fclose(f)) { perror(path); exit(1); }
}
static bool holds(const char *path, const void *data, size_t size) {
    static uint8_t got[SIZE + 1];
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    const size_t n = fread(got, 1, sizeof got, f);
    fclose(f);
    return n == size && !memcmp(got, data, size);
}
static int entries(void) {
    int n = 0;
    DIR *d = opendir(folder);
    for (struct dirent *e; (e = readdir(d));) n += strcmp(e->d_name, ".") && strcmp(e->d_name, "..");
    closedir(d);
    return n;
}
static void clear(void) {
    write_fails_at = read_fails_at = sync_error = rename_error = corrupt_at = short_reads = writes = reads = 0;
    cancel_at_sync = cancel_at_rename = NULL;
}

// 第 at 次报告进度时取消，0 是不取消
struct stop { struct import_task task; int at, calls; uint64_t last; };
static void going(void *context, uint64_t done, uint64_t total) {
    struct stop *s = context;
    CHECK(done >= s->last && done <= total && total == SIZE);
    s->last = done;
    if (++s->calls == s->at) CHECK(import_cancel(&s->task) == IMPORT_STOPPED);
}
static enum import_result bring(const char *from, const char *to, const char *name) {
    struct import_task task = {0};
    const enum import_result result = import_file(from, to, name, &task, NULL, NULL);
    CHECK(import_begin_install(&task) == (result == IMPORT_OK));   // 没有导入就不能安装
    return result;
}

// 在随机的时刻取消。取消成功和已经导入只能有一个成立
static long patience = 100000;    // 纳秒
static long clock_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000L + t.tv_nsec; }
static void *cancel_later(void *context) {
    struct import_task *task = context;
    const long until = clock_ns() + patience / 2 + rand() % (patience + 1);
    while (clock_ns() < until) { }
    return (void *)(intptr_t)import_cancel(task);
}
static void race(void) {
    int cancelled = 0;
    for (int i = 0; i < 400; i++) {
        put(source, wanted, 5000);
        put(target, "old", 3);
        struct import_task task = {0};
        pthread_t thread;
        pthread_create(&thread, NULL, cancel_later, &task);
        const enum import_result result = import_file(source, folder, "App.ipa", &task, NULL, NULL);
        const bool install = import_begin_install(&task);
        void *step;
        pthread_join(thread, &step);
        const bool imported = holds(target, wanted, 5000);
        CHECK(imported == (result == IMPORT_OK) && imported != ((intptr_t)step == IMPORT_STOPPED));
        CHECK(install == ((intptr_t)step == IMPORT_INSTALLING) && (imported || holds(target, "old", 3)));
        cancelled += !imported;
        // 取消得早就多等一会儿，晚了就少等：不论电脑快慢，时刻都落在提交前后，两种结果各占一半左右
        patience = imported ? patience * 9 / 10 + 1 : patience * 11 / 10 + 1;
    }
    CHECK(cancelled > 40 && cancelled < 360);
    put(source, wanted, SIZE);
}

int main(int count, char **arguments) {
    if (count != 2) return 2;
    snprintf(folder, sizeof folder, "%s/Install", arguments[1]);
    snprintf(source, sizeof source, "%s/App.ipa", arguments[1]);
    snprintf(target, sizeof target, "%s/Install/App.ipa", arguments[1]);
    mkdir(folder, 0755);
    for (int i = 0; i < SIZE; i++) wanted[i] = (uint8_t)(i * 31 >> 3);
    put(source, wanted, SIZE);

    // 第一次放进去，和换掉旧的
    CHECK(import_file(source, folder, "App.ipa", &(struct import_task){0}, NULL, NULL) == IMPORT_OK && holds(target, wanted, SIZE) && entries() == 1);
    put(target, "old", 3);
    struct stop never = {0};
    CHECK(import_file(source, folder, "App.ipa", &never.task, going, &never) == IMPORT_OK && holds(target, wanted, SIZE) && entries() == 1 && never.last == SIZE);
    struct stat info;
    CHECK(!stat(target, &info) && (info.st_mode & 0777) == 0644);
    clear(); short_reads = 1;
    put(target, "old", 3);
    CHECK(bring(source, folder, "App.ipa") == IMPORT_OK && holds(target, wanted, SIZE));

    // 每一种失败都保留旧文件
#define KEEPS_OLD(expected, call) do { put(target, "old", 3); CHECK((call) == (expected)); clear(); CHECK(holds(target, "old", 3) && entries() == 1); } while (0)
    for (int i = 1; i <= 3; i++) {
        clear(); write_fails_at = i;
        KEEPS_OLD(IMPORT_SPACE, bring(source, folder, "App.ipa"));
        clear(); corrupt_at = i;
        KEEPS_OLD(IMPORT_MISMATCH, bring(source, folder, "App.ipa"));
        clear(); read_fails_at = i;
        KEEPS_OLD(IMPORT_SOURCE, bring(source, folder, "App.ipa"));
    }
    // 提交之前的每一刻都能取消：排队时、复制时、写入磁盘时、核对时（never.calls 是整个过程报告进度的次数）
    CHECK(never.calls == 6);
    for (int i = 1; i <= never.calls; i++) {
        struct stop s = {.at = i};
        KEEPS_OLD(IMPORT_CANCELLED, import_file(source, folder, "App.ipa", &s.task, going, &s));
        CHECK(!import_begin_install(&s.task));
    }
    struct import_task task = {0};
    CHECK(import_cancel(&task) == IMPORT_STOPPED);
    KEEPS_OLD(IMPORT_CANCELLED, import_file(source, folder, "App.ipa", &task, NULL, NULL));
    CHECK(reads == 0 && !import_begin_install(&task));
    task.step = IMPORT_COPYING;
    cancel_at_sync = &task;
    KEEPS_OLD(IMPORT_CANCELLED, import_file(source, folder, "App.ipa", &task, NULL, NULL));
    CHECK(seen == IMPORT_STOPPED);
    // 提交之后取消不了：文件已经导入，但不再安装
    task.step = IMPORT_COPYING;
    cancel_at_rename = &task;
    CHECK(import_file(source, folder, "App.ipa", &task, NULL, NULL) == IMPORT_OK && holds(target, wanted, SIZE) && entries() == 1);
    // 改名的那一刻取消时还不能说已经导入
    CHECK(seen == IMPORT_FINISHING_ONLY && import_cancel(&task) == IMPORT_ONLY && !import_begin_install(&task));
    clear();
    task.step = IMPORT_COPYING;
    CHECK(import_file(source, folder, "App.ipa", &task, NULL, NULL) == IMPORT_OK && import_begin_install(&task));
    CHECK(import_cancel(&task) == IMPORT_INSTALLING && !import_begin_install(&task));
    // 改名失败就没有导入
    task.step = IMPORT_COPYING;
    rename_error = EIO;
    KEEPS_OLD(IMPORT_WRITE, import_file(source, folder, "App.ipa", &task, NULL, NULL));
    CHECK(!import_begin_install(&task) && import_cancel(&task) == IMPORT_STOPPED);
    // 改名时取消，改名又失败
    task.step = IMPORT_COPYING;
    cancel_at_rename = &task;
    rename_error = EIO;
    KEEPS_OLD(IMPORT_WRITE, import_file(source, folder, "App.ipa", &task, NULL, NULL));
    CHECK(seen == IMPORT_FINISHING_ONLY && import_cancel(&task) == IMPORT_STOPPED && !import_begin_install(&task));
    race();
    sync_error = ENOSPC;
    KEEPS_OLD(IMPORT_SPACE, bring(source, folder, "App.ipa"));
    sync_error = EIO;
    KEEPS_OLD(IMPORT_WRITE, bring(source, folder, "App.ipa"));
    KEEPS_OLD(IMPORT_SOURCE, bring("/does/not/exist", folder, "App.ipa"));
    KEEPS_OLD(IMPORT_SOURCE, bring(folder, folder, "App.ipa"));
    const char *bad[] = {"", ".", "..", "../App.ipa", "a/b", ".hidden"};
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) KEEPS_OLD(IMPORT_BAD_NAME, bring(source, folder, bad[i]));
    // 从这个文件夹里点开：来源就是目标，不能先删掉它
    put(target, wanted, SIZE);
    CHECK(bring(target, folder, "App.ipa") == IMPORT_OK && holds(target, wanted, SIZE) && entries() == 1);
    task.step = IMPORT_COPYING;
    import_cancel(&task);
    CHECK(import_file(target, folder, "App.ipa", &task, NULL, NULL) == IMPORT_CANCELLED && holds(target, wanted, SIZE));
    // 上次中断留下的临时文件会被清理
    char left[300];
    snprintf(left, sizeof left, "%s/.gts7l-import-abc123", folder);
    put(left, "x", 1);
    CHECK(bring(source, folder, "Other.ipa") == IMPORT_OK && entries() == 2);
    CHECK(bring(source, "/does/not/exist", "App.ipa") == IMPORT_WRITE);
    printf("import_file：%d 项检查，%d 项失败\n", checks, failures);
    return failures != 0;
}
