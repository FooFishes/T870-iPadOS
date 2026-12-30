#include "CameraLogic.h"

enum { setSlave = 1, report = 8, writeData = 9, readData = 10, reportInterrupt = 1u << 8 };

unsigned cci_write(uint8_t slave, uint16_t address, uint16_t value, unsigned bytes, uint32_t words[CCI_WORDS]) {
  const unsigned length = 2 + bytes;
  uint8_t packet[8] = {(uint8_t)(writeData | length << 4), (uint8_t)(address >> 8), (uint8_t)address};
  for (unsigned i = 0; i < bytes && i < 2; i++) packet[3 + i] = (uint8_t)(value >> 8 * (bytes - 1 - i));
  unsigned n = 0;
  words[n++] = setSlave | (uint32_t)(slave & 0x7f) << 4;
  for (unsigned at = 0; at <= length; at += 4)
    words[n++] = packet[at] | (uint32_t)packet[at + 1] << 8 | (uint32_t)packet[at + 2] << 16 | (uint32_t)packet[at + 3] << 24;
  words[n++] = report | reportInterrupt;
  return n;
}

unsigned cci_read(uint8_t slave, unsigned bytes, uint32_t words[CCI_WORDS]) {
  words[0] = setSlave | (uint32_t)(slave & 0x7f) << 4;
  words[1] = readData | bytes << 4;
  return 2;
}

uint16_t cci_value(uint32_t word, unsigned bytes) {
  uint16_t value = 0;
  for (unsigned i = 0; i < bytes && i < 2; i++) value = (uint16_t)(value << 8 | (word >> 8 * (i + 1) & 0xff));
  return value;
}

uint32_t source_config(unsigned source, unsigned half_divider) { return source << 8 | (half_divider - 1); }

int level_index(const uint8_t *table, uint32_t length, uint32_t least) {
  for (uint32_t i = 0; i < length / 2; i++) {
    const uint32_t level = table[2 * i] | (uint32_t)table[2 * i + 1] << 8;
    if (i && !level) break;
    if (level >= least) return (int)i;
  }
  return -1;
}

enum { VOTE_FIELD = 0x3fff };
static const uint32_t voteNow = 1u << 30, voteValid = 1u << 29;
uint32_t bus_vote_add(uint32_t before, uint32_t ours) {
  if (!(before & voteValid)) before = 0;
  uint32_t average = (before >> 14 & VOTE_FIELD) + (ours >> 14 & VOTE_FIELD), peak = (before & VOTE_FIELD) + (ours & VOTE_FIELD);
  if (average > VOTE_FIELD) average = VOTE_FIELD;
  if (peak > VOTE_FIELD) peak = VOTE_FIELD;
  return voteNow | voteValid | average << 14 | peak;
}

bool bus_vote_same(uint32_t a, uint32_t b) { return !((a ^ b) & ~voteNow); }

void loan_try(struct loan *l, bool take, uint32_t now, uint32_t then) { *l = (struct loan){take ? now : then, take ? then : now, LOAN_UNKNOWN}; }
void loan_tried(struct loan *l, bool take, bool confirmed) { l->state = !confirmed ? LOAN_UNKNOWN : take ? LOAN_HELD : LOAN_NONE; }

bool loan_settle(struct loan *l, bool read, uint32_t now) {
  if (l->state != LOAN_NONE && read && now == l->without) l->state = LOAN_NONE;           // 以为有的，读回来没有，也以硬件为准
  else if (l->state == LOAN_UNKNOWN && read && now == l->with) l->state = LOAN_HELD;
  return l->state != LOAN_UNKNOWN;
}

// 读到的票里肯定没有我们的份额。两个值都对不上、但仍然够大时，还是分不清
static void share_gone(struct bus_share *s, uint32_t now) {
  if (!(now & voteValid) || (now >> 14 & VOTE_FIELD) < (s->ours >> 14 & VOTE_FIELD) || (now & VOTE_FIELD) < (s->ours & VOTE_FIELD)) s->loan.state = LOAN_NONE;
}

enum share_step bus_share_add(struct bus_share *s, bool read, uint32_t now, uint32_t wanted, uint32_t *command) {
  now &= ~voteNow;
  if (!read) return SHARE_STUCK;
  share_gone(s, now);
  if (!loan_settle(&s->loan, read, now)) return SHARE_STUCK;
  if (s->loan.state == LOAN_HELD) return SHARE_DONE;
  *command = bus_vote_add(now, wanted);
  s->ours = (*command & (voteValid - 1)) - (now & voteValid ? now & (voteValid - 1) : 0);  // 到了上限时实际加上的比 wanted 少，按实际的记
  loan_try(&s->loan, true, now, *command & ~voteNow);
  return SHARE_WRITE;
}

enum share_step bus_share_remove(struct bus_share *s, bool read, uint32_t now, uint32_t *command) {
  now &= ~voteNow;
  if (s->loan.state == LOAN_NONE) return SHARE_DONE;
  if (!read) return SHARE_STUCK;
  share_gone(s, now);
  if (!loan_settle(&s->loan, read, now)) return SHARE_STUCK;
  if (s->loan.state == LOAN_NONE) return SHARE_DONE;
  const uint32_t average = now >> 14 & VOTE_FIELD, peak = now & VOTE_FIELD, ourAverage = s->ours >> 14 & VOTE_FIELD, ourPeak = s->ours & VOTE_FIELD;
  const uint32_t rest = (average > ourAverage ? average - ourAverage : 0) << 14 | (peak > ourPeak ? peak - ourPeak : 0);
  *command = rest ? voteNow | voteValid | rest : voteNow;
  loan_try(&s->loan, false, now, *command & ~voteNow);
  return SHARE_WRITE;
}

uint32_t csid_receiver(unsigned lanes, unsigned phy) { return (lanes - 1) | 0x3210u << 4 | phy << 20; }

uint32_t csid_stream(unsigned data_type) {
  enum { countBytes = 1u << 0, measure = 1u << 1, timestamp = 1u << 2, payloadOnly = 0xf };
  return countBytes | measure | timestamp | payloadOnly << 12 | data_type << 16;
}

int frame_done(struct frame_queue *q) {
  const int finished = q->writing;
  q->writing = q->next;
  q->next = -1;
  return finished;
}

void recovery_started(struct recovery *r, uint64_t now, bool ok) {
  r->last = now;
  r->good = 0;
  r->first = true;
  r->failed = !ok;
}

enum recovery_step recovery_look(struct recovery *r, uint64_t now, bool done, uint64_t period) {
  const uint64_t passed = now - r->last;
  if (done && r->first) {
    r->last = now;
    r->first = r->failed = false;
    return RECOVERY_SKIP;
  }
  if (done && passed <= period * 8 / 5) {
    r->last = now;
    if (r->good < RECOVERY_GOOD && ++r->good == RECOVERY_GOOD) r->tries = 0;
    return RECOVERY_DELIVER;
  }
  // 传感器从启动到第一帧要几百毫秒；启动失败时不用等那么久
  if (!done && passed <= (r->failed ? 100000000ull : r->first ? 1000000000ull : 5 * period)) return RECOVERY_WAIT;
  r->last = now;
  return r->tries++ < RECOVERY_TRIES ? RECOVERY_RESTART : RECOVERY_GIVE_UP;
}

bool claim_streams(struct stream_claim *claims, unsigned count, uint16_t half, claim_place place, void *context) {
  bool ok = true;
  for (struct stream_claim *c = claims; c < claims + count; c++) {
    if (!c->lower && !c->upper) c->lower = c->upper = place(context, c->stream, half, c->needed ? 4 : 1);
    if (!c->needed) continue;
    if (!c->lower) c->lower = place(context, c->stream, 0, 2);
    if (!c->upper) c->upper = place(context, c->stream | half, 0, 2);
    ok &= c->lower && c->upper;
  }
  return ok;
}

void claim_lost(struct stream_claim *claims, unsigned count, uint16_t half, uint16_t stream, uint16_t mask) {
  for (struct stream_claim *c = claims; c < claims + count; c++) {
    if (stream == c->stream) c->lower = false;
    if (stream == (c->stream | half) || (stream == c->stream && mask)) c->upper = false;
  }
}

enum { kindAndBank = 3u << 16 | 0xff };                                                    // S2CR 里其余的位由平板的固件决定
enum entry_state entry_look(uint32_t match, uint32_t target, uint32_t our_match, uint32_t our_target) {
  return match != our_match ? ENTRY_GONE : (target & kindAndBank) != (our_target & kindAndBank) ? ENTRY_AWAY : ENTRY_OURS;
}

enum stream_state stream_look(const uint32_t *match, const uint32_t *target, unsigned entries, uint16_t stream, uint32_t our_target) {
  enum stream_state state = STREAM_NONE;
  for (unsigned i = 0; i < entries; i++) {
    // 最高位是启用；低 15 位是编号，16 位起的 15 位是不用比较的位
    if (!(match[i] >> 31) || ((match[i] ^ stream) & ~(match[i] >> 16) & 0x7fff)) continue;
    if (state != STREAM_NONE) return STREAM_TWICE;
    state = (target[i] ^ our_target) & kindAndBank ? STREAM_ELSEWHERE : STREAM_OURS;
  }
  return state;
}
bool streams_ours(const uint32_t *match, const uint32_t *target, unsigned entries, const struct stream_claim *claims, unsigned count, uint16_t half, uint32_t our_target,
                  bool missing, uint16_t *bad) {
  for (unsigned i = 0; i < 2 * count; i++) {
    const uint16_t stream = (uint16_t)(claims[i / 2].stream | (i & 1 ? half : 0));
    if (!claims[i / 2].needed) continue;
    const enum stream_state state = stream_look(match, target, entries, stream, our_target);
    if (state != STREAM_OURS && !(missing && state == STREAM_NONE)) { *bad = stream; return false; }
  }
  *bad = 0;
  return true;
}
enum mapping_step mapping_decide(const struct mapping *m) {
  if (m->away) return MAPPING_REFUSE;                                                      // 不知道是谁改的，不能覆盖，等它恢复
  if (m->table) return m->complete ? MAPPING_READY : MAPPING_PLACE;
  if (m->placed) return MAPPING_REFUSE;                                                    // 登记还指着那张表，另选一张会使它们用错
  return m->failures < MAPPING_FAILURES ? MAPPING_PROGRAM : MAPPING_REFUSE;
}

uint32_t received_row(const uint8_t *data, uint32_t width, uint32_t height, uint8_t fill) {
  const uint32_t plain = width / 4 * 5, padded = (plain + 15) & ~15u;
  for (uint32_t at = plain * height; at < padded * height; at++)
    if (data[at] != fill) return padded;
  return plain;
}

struct raw_summary raw_look(const uint8_t *data, uint32_t width, uint32_t height, uint32_t row) {
  struct raw_summary s = {{0}, 1023, 0, 0};
  uint64_t sum[4] = {0}, differences = 0;
  uint32_t groups = 0;
  // 每 8 行取相邻两行，每 40 个字节取一组 4 个像素，足够看出画面是否正常
  for (uint32_t y = 0; y + 1 < height; y += 8)
    for (uint32_t x = 0; x + 5 <= width / 4 * 5; x += 40, groups++)
      for (unsigned line = 0; line < 2; line++) {
        const uint8_t *p = data + (uint64_t)(y + line) * row + x;
        uint16_t pixel[4];
        for (unsigned i = 0; i < 4; i++) {
          const uint16_t v = (uint16_t)(p[i] << 2 | (p[4] >> 2 * i & 3));
          pixel[i] = v;
          sum[2 * line + i % 2] += v;
          if (v < s.low) s.low = v;
          if (v > s.high) s.high = v;
        }
        for (unsigned i = 0; i < 2; i++) differences += pixel[i] > pixel[i + 2] ? pixel[i] - pixel[i + 2] : pixel[i + 2] - pixel[i];
      }
  for (unsigned i = 0; i < 4 && groups; i++) s.mean[i] = (uint16_t)(sum[i] / (2 * groups));
  if (groups) s.detail = (uint16_t)(10 * differences / (4 * groups));
  return s;
}

uint32_t frame_lines_for(uint32_t lines_30, uint32_t rate) {
  const uint64_t most = lines_30 > 0x7fff ? 0xffff : 2 * lines_30, lines = rate ? (lines_30 * 30000ull + rate / 2) / rate : lines_30;
  return lines < lines_30 ? lines_30 : (uint32_t)(lines > most ? most : lines);
}

uint32_t exposure_limit(uint32_t lines, uint32_t frame_lines, uint32_t margin) {
  const uint32_t most = frame_lines > margin ? frame_lines - margin : 1;
  return !lines ? 1 : lines > most ? most : lines;
}
