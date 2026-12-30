// SPDX-License-Identifier: MIT
#include "WifiKeys.h"
#include <string.h>

int keys_equal(const void *a, const void *b, size_t length) {
  const volatile uint8_t *x = a, *y = b;
  uint8_t difference = 0;
  while (length--) difference |= *x++ ^ *y++;
  return !difference;
}

void keys_wipe(void *bytes, size_t length) {
  for (volatile uint8_t *at = bytes; length; length--) *at++ = 0;
}

// ---- SHA-1 ----

struct sha1 { uint32_t state[5]; uint64_t length; uint8_t block[64]; };

static uint32_t roll(uint32_t value, unsigned by) { return value << by | value >> (32 - by); }

static void sha1_block(uint32_t state[5], const uint8_t *bytes) {
  uint32_t w[80], a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
  for (int i = 0; i < 16; i++) w[i] = (uint32_t)bytes[4 * i] << 24 | (uint32_t)bytes[4 * i + 1] << 16 | (uint32_t)bytes[4 * i + 2] << 8 | bytes[4 * i + 3];
  for (int i = 16; i < 80; i++) w[i] = roll(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
  for (int i = 0; i < 80; i++) {
    const uint32_t mix = i < 20 ? ((b & c) | (~b & d)) + 0x5a827999 : i < 40 ? (b ^ c ^ d) + 0x6ed9eba1
                       : i < 60 ? ((b & c) | (b & d) | (c & d)) + 0x8f1bbcdc : (b ^ c ^ d) + 0xca62c1d6;
    const uint32_t next = roll(a, 5) + mix + e + w[i];
    e = d; d = c; c = roll(b, 30); b = a; a = next;
  }
  state[0] += a; state[1] += b; state[2] += c; state[3] += d; state[4] += e;
}

static void sha1_start(struct sha1 *s) {
  static const uint32_t initial[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
  memcpy(s->state, initial, sizeof(initial));
  s->length = 0;
}

static void sha1_add(struct sha1 *s, const uint8_t *data, size_t length) {
  while (length--) {
    s->block[s->length++ % 64] = *data++;
    if (s->length % 64 == 0) sha1_block(s->state, s->block);
  }
}

static void sha1_end(struct sha1 *s, uint8_t result[20]) {
  const uint64_t bits = s->length * 8;
  const uint8_t one = 0x80, zero = 0;
  sha1_add(s, &one, 1);
  while (s->length % 64 != 56) sha1_add(s, &zero, 1);
  for (int i = 7; i >= 0; i--) { const uint8_t byte = (uint8_t)(bits >> 8 * i); sha1_add(s, &byte, 1); }
  for (int i = 0; i < 20; i++) result[i] = (uint8_t)(s->state[i / 4] >> (24 - 8 * (i % 4)));
}

// 密钥只处理一次，之后每次签名从这两个状态开始。4096 次重复时省一半时间
struct hmac { struct sha1 inner, outer; };

static void hmac_start(struct hmac *h, const uint8_t *key, size_t length) {
  uint8_t pad[64] = {0};
  if (length > 64) { struct sha1 s; sha1_start(&s); sha1_add(&s, key, length); sha1_end(&s, pad); keys_wipe(&s, sizeof(s)); }
  else memcpy(pad, key, length);
  for (int i = 0; i < 64; i++) pad[i] ^= 0x36;
  sha1_start(&h->inner); sha1_add(&h->inner, pad, 64);
  for (int i = 0; i < 64; i++) pad[i] ^= 0x36 ^ 0x5c;
  sha1_start(&h->outer); sha1_add(&h->outer, pad, 64);
  keys_wipe(pad, sizeof(pad));
}

static void hmac_end(const struct hmac *h, struct sha1 *inner, uint8_t result[20]) {
  struct sha1 outer = h->outer;
  sha1_end(inner, result);
  sha1_add(&outer, result, 20); sha1_end(&outer, result);
  keys_wipe(inner, sizeof(*inner)); keys_wipe(&outer, sizeof(outer));
}

void keys_hmac_sha1(const uint8_t *key, size_t keyLength, const uint8_t *data, size_t length, uint8_t result[20]) {
  struct hmac h;
  hmac_start(&h, key, keyLength);
  struct sha1 s = h.inner;
  sha1_add(&s, data, length);
  hmac_end(&h, &s, result);
  keys_wipe(&h, sizeof(h));
}

void keys_from_password(const char *password, size_t length, const uint8_t *ssid, size_t ssidLength, uint8_t result[32]) {
  struct hmac h;
  hmac_start(&h, (const uint8_t *)password, length);
  for (uint8_t part = 1; part <= 2; part++) {
    const uint8_t number[4] = {0, 0, 0, part};
    uint8_t turn[20], total[20];
    struct sha1 s = h.inner;
    sha1_add(&s, ssid, ssidLength); sha1_add(&s, number, 4);
    hmac_end(&h, &s, turn);
    memcpy(total, turn, 20);
    for (int i = 1; i < 4096; i++) {
      s = h.inner;
      sha1_add(&s, turn, 20);
      hmac_end(&h, &s, turn);
      for (int n = 0; n < 20; n++) total[n] ^= turn[n];
    }
    memcpy(result + 20 * (part - 1), total, part == 1 ? 20 : 12);
    keys_wipe(turn, sizeof(turn)); keys_wipe(total, sizeof(total));
  }
  keys_wipe(&h, sizeof(h));
}

void keys_for_session(const uint8_t master[32], const uint8_t *station, const uint8_t *ap, const uint8_t *stationNonce, const uint8_t *apNonce, uint8_t result[48]) {
  static const char label[] = "Pairwise key expansion";           // 结尾的 0 也算在内
  uint8_t data[sizeof(label) + 77], digest[20], *at = data;
  const int addresses = memcmp(station, ap, 6) < 0, nonces = memcmp(stationNonce, apNonce, 32) < 0;
  memcpy(at, label, sizeof(label)); at += sizeof(label);
  memcpy(at, addresses ? station : ap, 6); memcpy(at + 6, addresses ? ap : station, 6); at += 12;
  memcpy(at, nonces ? stationNonce : apNonce, 32); memcpy(at + 32, nonces ? apNonce : stationNonce, 32); at += 64;
  for (uint8_t i = 0; i < 3; i++) {
    *at = i;
    keys_hmac_sha1(master, 32, data, sizeof(data), digest);
    memcpy(result + 20 * i, digest, i < 2 ? 20 : 8);
  }
  keys_wipe(digest, sizeof(digest));
}

// ---- AES-128 解密 ----

static uint8_t times(uint8_t a, uint8_t b) {                       // GF(2^8) 上的乘法
  uint8_t result = 0;
  for (; b; b >>= 1, a = (uint8_t)(a << 1 ^ (a >> 7) * 0x1b)) result ^= (uint8_t)(-(b & 1) & a);
  return result;
}

struct aes { uint8_t round[176], substitute[256], reverse[256]; };

static void aes_start(struct aes *aes, const uint8_t key[16]) {
  // p 走遍所有非零元素，q 始终是它的倒数
  uint8_t p = 1, q = 1;
  do {
    p = (uint8_t)(p ^ p << 1 ^ (p >> 7) * 0x1b);
    q ^= (uint8_t)(q << 1); q ^= (uint8_t)(q << 2); q ^= (uint8_t)(q << 4); q ^= (uint8_t)((q >> 7) * 0x09);
    const uint8_t s = (uint8_t)(q ^ (q << 1 | q >> 7) ^ (q << 2 | q >> 6) ^ (q << 3 | q >> 5) ^ (q << 4 | q >> 4) ^ 0x63);
    aes->substitute[p] = s; aes->reverse[s] = p;
  } while (p != 1);
  aes->substitute[0] = 0x63; aes->reverse[0x63] = 0;

  memcpy(aes->round, key, 16);
  uint8_t constant = 1;
  for (int i = 16; i < 176; i += 4) {
    uint8_t word[4];
    memcpy(word, aes->round + i - 4, 4);
    if (i % 16 == 0) {
      const uint8_t first = word[0];
      word[0] = aes->substitute[word[1]] ^ constant; word[1] = aes->substitute[word[2]]; word[2] = aes->substitute[word[3]]; word[3] = aes->substitute[first];
      constant = times(constant, 2);
    }
    for (int n = 0; n < 4; n++) aes->round[i + n] = aes->round[i + n - 16] ^ word[n];
  }
}

static void aes_decrypt(const struct aes *aes, uint8_t block[16]) {
  for (int i = 0; i < 16; i++) block[i] ^= aes->round[160 + i];
  for (int round = 9; round >= 0; round--) {
    uint8_t moved[16];
    for (int i = 0; i < 16; i++) moved[(i + 4 * (i % 4)) % 16] = aes->reverse[block[i]];
    for (int i = 0; i < 16; i++) moved[i] ^= aes->round[16 * round + i];
    for (int i = 0; i < 16; i++) {
      const uint8_t *column = moved + i / 4 * 4;
      block[i] = !round ? moved[i] : times(column[i % 4], 14) ^ times(column[(i + 1) % 4], 11) ^ times(column[(i + 2) % 4], 13) ^ times(column[(i + 3) % 4], 9);
    }
  }
}

int keys_unwrap(const uint8_t key[16], const uint8_t *wrapped, size_t length, uint8_t *plain) {
  static const uint8_t expected[8] = {0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6};
  if (length < 24 || length % 8) return -1;
  const size_t count = length / 8 - 1;
  struct aes aes;
  uint8_t block[16];
  aes_start(&aes, key);
  memcpy(block, wrapped, 8);
  memmove(plain, wrapped + 8, length - 8);
  for (int pass = 5; pass >= 0; pass--) {
    for (size_t i = count; i; i--) {
      const uint64_t step = count * (size_t)pass + i;
      for (int n = 0; n < 8; n++) block[n] ^= (uint8_t)(step >> 8 * (7 - n));
      memcpy(block + 8, plain + 8 * (i - 1), 8);
      aes_decrypt(&aes, block);
      memcpy(plain + 8 * (i - 1), block + 8, 8);
    }
  }
  const int good = keys_equal(block, expected, 8);
  keys_wipe(&aes, sizeof(aes)); keys_wipe(block, sizeof(block));
  if (!good) keys_wipe(plain, length - 8);
  return good ? 0 : -1;
}
