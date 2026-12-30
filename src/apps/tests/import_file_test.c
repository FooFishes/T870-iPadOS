// import_file.c 的主机测试，由 run.sh 编译运行。各种失败之后，原来的同名文件都要完整，也不能留下别的文件。
// 写入和读取的错误由这里的 write、read、fsync 模拟（run.sh 用链接器的 --wrap 换上）。
#include "../Installer/import_file.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("失败 %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

enum { SIZE = 700001 };
static int write_fails_at, read_fails_at, sync_error, corrupt_at, short_reads;   // 第几次调用出错，0 是不出错
static int writes, reads;
ssize_t __real_write(int, const void *, size_t);
ssize_t __real_read(int, void *, size_t);
int __real_fsync(int);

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
    if (sync_error) { errno = sync_error; return -1; }
    return __real_fsync(file);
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
static void clear(void) { write_fails_at = read_fails_at = sync_error = corrupt_at = short_reads = writes = reads = 0; }

struct stop { uint64_t after, last; };
static bool going(void *context, uint64_t done, uint64_t total) {
    struct stop *s = context;
    CHECK(done >= s->last && done <= total && total == SIZE);
    s->last = done;
    return done < s->after;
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
    CHECK(import_file(source, folder, "App.ipa", NULL, NULL) == IMPORT_OK && holds(target, wanted, SIZE) && entries() == 1);
    put(target, "old", 3);
    struct stop never = {UINT64_MAX, 0};
    CHECK(import_file(source, folder, "App.ipa", going, &never) == IMPORT_OK && holds(target, wanted, SIZE) && entries() == 1 && never.last == SIZE);
    struct stat info;
    CHECK(!stat(target, &info) && (info.st_mode & 0777) == 0644);
    clear(); short_reads = 1;
    put(target, "old", 3);
    CHECK(import_file(source, folder, "App.ipa", NULL, NULL) == IMPORT_OK && holds(target, wanted, SIZE));

    // 每一种失败都保留旧文件
#define KEEPS_OLD(expected, call) do { put(target, "old", 3); CHECK((call) == (expected)); clear(); CHECK(holds(target, "old", 3) && entries() == 1); } while (0)
    for (int i = 1; i <= 3; i++) {
        clear(); write_fails_at = i;
        KEEPS_OLD(IMPORT_SPACE, import_file(source, folder, "App.ipa", NULL, NULL));
        clear(); corrupt_at = i;
        KEEPS_OLD(IMPORT_MISMATCH, import_file(source, folder, "App.ipa", NULL, NULL));
        struct stop s = {(uint64_t)i * 200000, 0};
        KEEPS_OLD(IMPORT_CANCELLED, import_file(source, folder, "App.ipa", going, &s));
        clear(); read_fails_at = i;
        KEEPS_OLD(IMPORT_SOURCE, import_file(source, folder, "App.ipa", NULL, NULL));
    }
    sync_error = ENOSPC;
    KEEPS_OLD(IMPORT_SPACE, import_file(source, folder, "App.ipa", NULL, NULL));
    sync_error = EIO;
    KEEPS_OLD(IMPORT_WRITE, import_file(source, folder, "App.ipa", NULL, NULL));
    KEEPS_OLD(IMPORT_SOURCE, import_file("/does/not/exist", folder, "App.ipa", NULL, NULL));
    KEEPS_OLD(IMPORT_SOURCE, import_file(folder, folder, "App.ipa", NULL, NULL));
    const char *bad[] = {"", ".", "..", "../App.ipa", "a/b", ".hidden"};
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) KEEPS_OLD(IMPORT_BAD_NAME, import_file(source, folder, bad[i], NULL, NULL));
    // 从这个文件夹里点开：来源就是目标，不能先删掉它
    put(target, wanted, SIZE);
    CHECK(import_file(target, folder, "App.ipa", NULL, NULL) == IMPORT_OK && holds(target, wanted, SIZE) && entries() == 1);
    // 上次中断留下的临时文件会被清理
    char left[300];
    snprintf(left, sizeof left, "%s/.gts7l-import-abc123", folder);
    put(left, "x", 1);
    CHECK(import_file(source, folder, "Other.ipa", NULL, NULL) == IMPORT_OK && entries() == 2);
    CHECK(import_file(source, "/does/not/exist", "App.ipa", NULL, NULL) == IMPORT_WRITE);
    printf("import_file：%d 项检查，%d 项失败\n", checks, failures);
    return failures != 0;
}
