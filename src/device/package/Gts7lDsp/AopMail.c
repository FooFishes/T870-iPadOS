/* SPDX-License-Identifier: MIT */
#include "AopMail.h"

enum {
  marker = 0x00, version = 0x04,
  theirLink = 0x0c, theirLinkSeen = 0x10, theirChannel = 0x14, theirChannelSeen = 0x18,
  ourLink = 0x24, ourLinkSeen = 0x28, ourChannel = 0x2c, ourChannelSeen = 0x30, ourSize = 0x34, ourOffset = 0x38,
  mostWait = 1000, mostText = 64,
};
static const uint32_t magic = 0x4d41494c, up = 0xffff;   /* "MAIL" */

static int becomes(struct aop_mail *m, unsigned offset, uint32_t value) {
  for (int i = 0; i < mostWait; i++) {
    if (m->read(m->context, offset) == value) return 1;
    m->rest(m->context);
  }
  return 0;
}

int aop_mail_open(struct aop_mail *m) {
  if (m->read(m->context, marker) != magic) return 1;
  if (m->read(m->context, version) != 1) return 2;
  m->offset = m->read(m->context, ourOffset);
  m->size = m->read(m->context, ourSize);
  if (m->size < mostText + 4 || m->size > 0x1000 || !m->offset || m->offset > 0x1000 || m->offset & 3) return 3;
  m->write(m->context, theirLinkSeen, m->read(m->context, theirLink));
  m->write(m->context, ourLink, up);
  m->kick(m->context);
  if (!becomes(m, ourLinkSeen, up)) return 4;
  m->write(m->context, ourChannel, up);
  m->kick(m->context);
  if (!becomes(m, theirChannel, up)) return 5;
  m->write(m->context, theirChannelSeen, up);
  m->kick(m->context);
  return becomes(m, ourChannelSeen, up) ? 0 : 6;
}

int aop_mail_send(struct aop_mail *m, const char *text) {
  /* 固定 64 字节，不足的部分填零 */
  uint32_t words[mostText / 4] = {0}, length = 0;
  while (text[length]) {
    if (length >= mostText - 1) return 1;
    words[length / 4] |= (uint32_t)(uint8_t)text[length] << 8 * (length & 3);
    length++;
  }
  if (m->read(m->context, m->offset)) return 2;            /* 上一条还没有被取走 */
  for (unsigned i = 0; i < mostText / 4; i++) m->write(m->context, m->offset + 4 + 4 * i, words[i]);
  m->write(m->context, m->offset, mostText);
  (void)m->read(m->context, m->offset);
  m->kick(m->context);
  if (becomes(m, m->offset, 0)) return 0;
  m->write(m->context, m->offset, 0);
  return 3;
}
