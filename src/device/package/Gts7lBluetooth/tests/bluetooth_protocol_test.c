// 在电脑上运行：run.sh [固件目录]
#include "../BluetoothProtocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("第 %d 行：%s\n", __LINE__, #x); } } while (0)

static void framing(void) {
  static struct bt_framer f;
  const uint8_t stream[] = {4, 0x0e, 4, 1, 3, 0x0c, 0, 0xfd, 0x77, 2, 1, 0x20, 3, 0, 9, 8, 7, 4, 0x13, 0, 1, 3, 0x0c, 0};
  const uint32_t lengths[] = {7, 1, 8, 3, 4};
  unsigned at = 0;
  for (unsigned i = 0; i < sizeof(stream); i++) {
    uint32_t n = bt_frame(&f, stream[i]);
    if (n) { CHECK(at < 5 && n == lengths[at]); at++; if (at == 3) CHECK(!memcmp(f.packet, stream + 9, 8)); }
  }
  CHECK(at == 5 && f.lost == 1 && f.have == 0);
  const uint8_t huge[] = {2, 0, 0, 0xff, 0xff};
  for (unsigned i = 0; i < 5; i++) CHECK(!bt_frame(&f, huge[i]));
  CHECK(f.have == 0 && f.lost == 6);
  srand(1);
  for (unsigned i = 0; i < 2000000; i++) { uint32_t n = bt_frame(&f, (uint8_t)rand()); if (n > sizeof(f.packet) || f.have >= sizeof(f.packet)) { CHECK(0); break; } }
  checks++;
}

static void answers(void) {
  uint8_t out[BT_COMMAND_BYTES], event[BT_ANSWER_BYTES], status = 9;
  CHECK(bt_command(out, BT_RESET, NULL, 0) == 4 && !memcmp(out, "\1\3\x0c\0", 4) && bt_answer(out, 4, event) == 0);
  CHECK(bt_command(out, 0xfc18, "abcdef", 6) == 10 && bt_answer(out, 10, event) == 7);
  CHECK(bt_answers(event, 7, 0xfc18, &status) && status == 1 && !bt_answers(event, 7, 0xfc19, &status));
  CHECK(!bt_answer(out, 3, event));
  uint8_t version[] = {4, 0x0e, 12, 1, 1, 0x10, 0, 11, 1, 2, 11, 0x1d, 0, 4, 3};
  bt_disguise(version, 14); CHECK(version[11] == 0x1d);
  bt_disguise(version, 15); CHECK(version[11] == 15 && version[12] == 0 && version[13] == 4 && version[10] == 11);
  CHECK(bt_command(out, 0x0c5b, "\1", 1) == 5 && bt_answer(out, 5, event) == 7 && bt_answers(event, 7, 0x0c5b, &status) && !status);
  CHECK(bt_command(out, 0x0c5a, NULL, 0) == 4 && bt_answer(out, 4, event) == 8 && event[2] == 5 && bt_answers(event, 8, 0x0c5a, &status) && !status && !event[7]);
  CHECK(bt_command(out, 0x204a, NULL, 0) == 4 && bt_answer(out, 4, event) == 8 && bt_answers(event, 8, 0x204a, &status) && !status && !event[7]);
  CHECK(bt_command(out, 0x200c, "\1\x1d", 2) == 6 && !bt_answer(out, 6, event));
  bt_adapt(out, 6); CHECK(!memcmp(out, "\1\x0c\x20\2\1\1", 6));
  CHECK(bt_command(out, 0x200b, "\1\x1d", 2) == 6); bt_adapt(out, 6); CHECK(out[5] == 0x1d);
  uint8_t features[15] = {4, 0x0e, 12, 1, 3, 0x20, 0, 0xff, 0xfd, 0x81, 0x0f};
  bt_disguise(features, 14); CHECK(features[8] == 0xfd);
  bt_disguise(features, 15); CHECK(features[7] == 0xff && features[8] == 0xcd && features[9] == 0x81 && features[10] == 0x0c);
  uint8_t commands[71] = {4, 0x0e, 68, 1, 2, 0x10, 0};
  commands[25] = 0x83; bt_disguise(commands, 70); CHECK(commands[25] == 0x83);
  bt_disguise(commands, 71); CHECK(commands[25] == 0x8f && !commands[24] && !commands[26]);
  const uint8_t vendor[] = {4, 0xff, 14, 0, 2, 0x10, 0, 0, 0, 0xef, 0x5d, 0, 2, 0x1, 0x02, 0x0a, 0x40};
  struct qca_version v;
  CHECK(qca_read_version(vendor, 17, &v) && v.product == 16 && v.patch == 0x5def && v.rom == 0x200 && v.chip == 0x400a0201 && qca_file_version(&v) == 0x20);
  CHECK(!qca_read_version(vendor, 16, &v));
  const uint8_t complete[] = {4, 0x0e, 18, 1, 0, 0xfc, 0, 0x19, 12, 0x10, 0, 0, 0, 0xef, 0x5d, 0, 2, 0x1, 0x02, 0x0a, 0x40};
  v = (struct qca_version){0};
  CHECK(qca_read_version(complete, 21, &v) && v.product == 16 && v.patch == 0x5def && v.rom == 0x200 && v.chip == 0x400a0201 && !qca_read_version(complete, 20, &v));
  CHECK(!qca_answers(complete, 21, QCA_SEND, &status));
  const uint8_t segment[] = {4, 0x0e, 5, 1, 0, 0xfc, 0, 0x1e}, old[] = {4, 0xff, 3, 0, 4, 1};
  CHECK(qca_answers(segment, 8, QCA_SEND, &status) && !status && qca_answers(old, 6, QCA_SEND, &status) && status == 1);
  const uint8_t failed[] = {4, 0x0f, 4, 1, 1, 0, 0xfc};
  CHECK(bt_answers(failed, 7, QCA_PATCH, &status) && status == 1);
}

static uint8_t *load(const char *folder, const char *name, size_t *length) {
  char path[600]; snprintf(path, sizeof(path), "%s/%s", folder, name);
  FILE *file = fopen(path, "rb"); if (!file) return NULL;
  uint8_t *bytes = malloc(1 << 20); *length = fread(bytes, 1, 1 << 20, file); fclose(file);
  return realloc(bytes, *length);
}

static void files(const char *folder) {
  size_t length = 0;
  bool silent = false;
  uint8_t *patch = load(folder, "htbtfw20.tlv", &length);
  if (!patch) { printf("没有固件，跳过\n"); return; }
  CHECK(qca_patch_valid(patch, length, &silent) && silent && !qca_patch_valid(patch, length - 1, &silent));
  uint8_t parameters[QCA_SEGMENT + 2]; size_t at = 0; unsigned segments = 0;
  for (uint8_t n; (n = qca_segment(patch, length, at, parameters)); at += n, segments++) CHECK(parameters[0] == 0x1e && parameters[1] == n && !memcmp(parameters + 2, patch + at, n));
  CHECK(at == length && segments == (length + 242) / 243);
  free(patch);
  uint8_t *settings = load(folder, "htnv20.bin", &length), *before = malloc(length);
  memcpy(before, settings, length);
  CHECK(qca_settings_prepare(settings, length, (const uint8_t *)"\2\0\0\0\0\2", QCA_SPEED_3200000));
  unsigned changed = 0;
  for (size_t i = 0; i < length; i++) changed += settings[i] != before[i];
  printf("设置文件改了 %u 字节\n", changed);
  CHECK(changed <= 9 && !memcmp(settings + 0x5c, "\2\0\0\0\0\2", 6));
  for (size_t cut = 0; cut < length; cut += 7) {                      // 截断的文件不能越界
    uint8_t *part = malloc(cut ? cut : 1); memcpy(part, before, cut);
    if (cut > 4) { part[1] = (uint8_t)(cut - 4); part[2] = (uint8_t)((cut - 4) >> 8); part[3] = 0; }
    qca_settings_prepare(part, cut, (const uint8_t *)"\2\0\0\0\0\2", 17); free(part); checks++;
  }
  free(settings); free(before);
}

int main(int count, char **arguments) {
  framing(); answers(); files(count > 1 ? arguments[1] : ".");
  printf("%u 项检查，%u 项失败\n", checks, failures);
  return failures != 0;
}
