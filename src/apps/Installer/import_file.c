// 见 import_file.h
#include "import_file.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PREFIX ".gts7l-import-"
enum { CHUNK = 256 * 1024, PATH_ROOM = 1024 };

static bool advance(struct import_task *task, int from, enum import_step to) { return atomic_compare_exchange_strong(&task->step, &from, to); }
static bool stopped(struct import_task *task) { return atomic_load(&task->step) != IMPORT_COPYING; }

enum import_step import_cancel(struct import_task *task) {
    // 按先后顺序试。没有换成，说明后台线程刚好走到了后面
    if (!advance(task, IMPORT_COPYING, IMPORT_STOPPED) && !advance(task, IMPORT_FINISHING, IMPORT_FINISHING_ONLY))
        advance(task, IMPORT_IMPORTED, IMPORT_ONLY);
    return atomic_load(&task->step);
}

bool import_begin_install(struct import_task *task) { return advance(task, IMPORT_IMPORTED, IMPORT_INSTALLING); }

// 读满 size 字节或读到结尾。返回读到的长度，出错时是 -1
static ssize_t read_full(int file, uint8_t *data, size_t size) {
    size_t done = 0;
    while (done < size) {
        const ssize_t n = read(file, data + done, size - done);
        if (n == 0) break;
        if (n > 0) done += (size_t)n;
        else if (errno != EINTR) return -1;
    }
    return (ssize_t)done;
}

static bool write_full(int file, const uint8_t *data, size_t size) {
    while (size) {
        const ssize_t n = write(file, data, size);
        if (n > 0) { data += n; size -= (size_t)n; }
        else if (n == 0 || errno != EINTR) return false;
    }
    return true;
}

static enum import_result write_error(void) { return errno == ENOSPC || errno == EDQUOT ? IMPORT_SPACE : IMPORT_WRITE; }

// 上次复制到一半程序被结束时留下的
static void remove_leftovers(const char *folder) {
    DIR *d = opendir(folder);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        if (!strncmp(e->d_name, PREFIX, sizeof PREFIX - 1)) unlinkat(dirfd(d), e->d_name, 0);
    }
    closedir(d);
}

static enum import_result copy(int from, int to, uint64_t total, uint8_t *data, uint8_t *again, struct import_task *task,
                               import_progress progress, void *context) {
    uint64_t done = 0;
    for (;;) {
        const ssize_t n = read_full(from, data, CHUNK);
        if (n < 0) return IMPORT_SOURCE;
        if (n == 0) break;
        if (!write_full(to, data, (size_t)n)) return write_error();
        done += (uint64_t)n;
        if (progress) progress(context, done, total);
        if (stopped(task)) return IMPORT_CANCELLED;
    }
    if (done != total) return IMPORT_SOURCE;    // 来源没有读完，或者还在变化
    // 空间不足等错误有时到这里才报告
    if (fsync(to)) return write_error();
    if (lseek(from, 0, SEEK_SET) || lseek(to, 0, SEEK_SET)) return IMPORT_WRITE;
    for (;;) {
        const ssize_t n = read_full(from, data, CHUNK), m = read_full(to, again, CHUNK);
        if (n < 0) return IMPORT_SOURCE;
        if (n != m || memcmp(data, again, (size_t)n)) return IMPORT_MISMATCH;
        if (n == 0) return IMPORT_OK;
        if (progress) progress(context, total, total);
        if (stopped(task)) return IMPORT_CANCELLED;
    }
}

static enum import_result import(const char *from, const char *folder, const char *name, struct import_task *task,
                                 import_progress progress, void *context) {
    char target[PATH_ROOM], part[PATH_ROOM];
    // 不能跑到别的文件夹里去，也不能是隐藏文件
    if (!name[0] || name[0] == '.' || strchr(name, '/')) return IMPORT_BAD_NAME;
    if (snprintf(target, sizeof target, "%s/%s", folder, name) >= (int)sizeof target ||
        snprintf(part, sizeof part, "%s/" PREFIX "XXXXXX", folder) >= (int)sizeof part) return IMPORT_BAD_NAME;
    if (stopped(task)) return IMPORT_CANCELLED;    // 排队时就取消了
    const int source = open(from, O_RDONLY | O_CLOEXEC);
    struct stat info, old;
    if (source < 0) return IMPORT_SOURCE;
    if (fstat(source, &info) || !S_ISREG(info.st_mode) || info.st_size <= 0) { close(source); return IMPORT_SOURCE; }
    if (!stat(target, &old) && old.st_dev == info.st_dev && old.st_ino == info.st_ino) {
        close(source);
        return advance(task, IMPORT_COPYING, IMPORT_IMPORTED) ? IMPORT_OK : IMPORT_CANCELLED;
    }

    remove_leftovers(folder);
    enum import_result result = IMPORT_WRITE;
    uint8_t *data = malloc(2 * CHUNK);
    const int file = data ? mkstemp(part) : -1;
    if (file >= 0) {
        result = copy(source, file, (uint64_t)info.st_size, data, data + CHUNK, task, progress, context);
        if (result == IMPORT_OK && fchmod(file, 0644)) result = IMPORT_WRITE;
        if (close(file) && result == IMPORT_OK) result = write_error();
        // 提交点：换成“正在改名”之后马上改名
        if (result == IMPORT_OK && !advance(task, IMPORT_COPYING, IMPORT_FINISHING)) result = IMPORT_CANCELLED;
        if (result == IMPORT_OK && rename(part, target)) result = write_error();
        if (result == IMPORT_OK && !advance(task, IMPORT_FINISHING, IMPORT_IMPORTED)) advance(task, IMPORT_FINISHING_ONLY, IMPORT_ONLY);
        if (result != IMPORT_OK) unlink(part);
    } else if (data) {
        result = write_error();
    }
    free(data);
    close(source);
    return result;
}

enum import_result import_file(const char *from, const char *folder, const char *name, struct import_task *task,
                               import_progress progress, void *context) {
    const enum import_result result = import(from, folder, name, task, progress, context);
    if (result != IMPORT_OK) atomic_store(&task->step, IMPORT_STOPPED);    // 改名可能失败，那时并没有导入
    return result;
}
