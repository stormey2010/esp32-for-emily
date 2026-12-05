// Self-contained crypto for the AiDot protocol (no mbedTLS API dependency, so it
// builds on every ESP32 Arduino core — 2.x, 3.x and 4.x/mbedTLS 4 alike):
//  - AES-ECB + PKCS7 (128/192/256-bit keys): LAN discovery and bulb traffic.
//  - RSA public-key encrypt, PKCS#1 v1.5, + base64: the cloud login password.
// Verified against Python `cryptography` by tools/test_crypto.py.
#pragma once

#include <stdint.h>
#include <string.h>

#include <string>
#include <vector>

namespace aidot_crypto {

// ------------------------------------------------------------------ AES

struct AesTables {
  uint8_t sbox[256], inv[256];
  AesTables() {
    // Generate the S-box from GF(2^8) inverses (avoids hand-typed tables).
    uint8_t p = 1, q = 1;
    do {
      p = (uint8_t)(p ^ (uint8_t)(p << 1) ^ ((p & 0x80) ? 0x1B : 0));
      q ^= (uint8_t)(q << 1);
      q ^= (uint8_t)(q << 2);
      q ^= (uint8_t)(q << 4);
      if (q & 0x80) q ^= 0x09;
      uint8_t x = q ^ rotl(q, 1) ^ rotl(q, 2) ^ rotl(q, 3) ^ rotl(q, 4);
      sbox[p] = x ^ 0x63;
    } while (p != 1);
    sbox[0] = 0x63;
    for (int i = 0; i < 256; i++) inv[sbox[i]] = (uint8_t)i;
  }
  static uint8_t rotl(uint8_t v, int s) { return (uint8_t)((v << s) | (v >> (8 - s))); }
};

static const AesTables& aesTables() {
  static AesTables t;
  return t;
}

static inline uint8_t xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1B : 0)); }

static inline uint8_t gmul(uint8_t a, uint8_t b) {
  uint8_t r = 0;
  while (b) {
    if (b & 1) r ^= a;
    a = xtime(a);
    b >>= 1;
  }
  return r;
}

struct Aes {
  uint8_t rk[240];
  int nr = 0;

  bool setKey(const uint8_t* key, size_t keyLen) {
    if (keyLen != 16 && keyLen != 24 && keyLen != 32) return false;
    const uint8_t* S = aesTables().sbox;
    const int nk = (int)keyLen / 4;
    nr = nk + 6;
    const int total = 4 * (nr + 1);
    memcpy(rk, key, keyLen);
    uint8_t rcon = 1;
    for (int i = nk; i < total; i++) {
      uint8_t t[4];
      memcpy(t, rk + (i - 1) * 4, 4);
      if (i % nk == 0) {
        uint8_t u = t[0];
        t[0] = S[t[1]] ^ rcon;
        t[1] = S[t[2]];
        t[2] = S[t[3]];
        t[3] = S[u];
        rcon = xtime(rcon);
      } else if (nk > 6 && i % nk == 4) {
        for (int k = 0; k < 4; k++) t[k] = S[t[k]];
      }
      for (int k = 0; k < 4; k++) rk[i * 4 + k] = rk[(i - nk) * 4 + k] ^ t[k];
    }
    return true;
  }

  void addKey(uint8_t* s, int round) const {
    for (int i = 0; i < 16; i++) s[i] ^= rk[round * 16 + i];
  }

  void encryptBlock(uint8_t* s) const {
    const uint8_t* S = aesTables().sbox;
    uint8_t t[16];
    addKey(s, 0);
    for (int round = 1; round <= nr; round++) {
      for (int c = 0; c < 4; c++)  // SubBytes + ShiftRows
        for (int r = 0; r < 4; r++) t[c * 4 + r] = S[s[((c + r) & 3) * 4 + r]];
      if (round != nr) {  // MixColumns
        for (int c = 0; c < 4; c++) {
          uint8_t* a = t + c * 4;
          uint8_t all = a[0] ^ a[1] ^ a[2] ^ a[3], a0 = a[0];
          a[0] ^= all ^ xtime(a[0] ^ a[1]);
          a[1] ^= all ^ xtime(a[1] ^ a[2]);
          a[2] ^= all ^ xtime(a[2] ^ a[3]);
          a[3] ^= all ^ xtime(a[3] ^ a0);
        }
      }
      memcpy(s, t, 16);
      addKey(s, round);
    }
  }

  void decryptBlock(uint8_t* s) const {
    const uint8_t* I = aesTables().inv;
    uint8_t t[16];
    addKey(s, nr);
    for (int round = nr - 1; round >= 0; round--) {
      for (int c = 0; c < 4; c++)  // InvShiftRows + InvSubBytes
        for (int r = 0; r < 4; r++) t[((c + r) & 3) * 4 + r] = I[s[c * 4 + r]];
      memcpy(s, t, 16);
      addKey(s, round);
      if (round != 0) {  // InvMixColumns
        for (int c = 0; c < 4; c++) {
          uint8_t* a = s + c * 4;
          uint8_t a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3];
          a[0] = gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9);
          a[1] = gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13);
          a[2] = gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11);
          a[3] = gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14);
        }
      }
    }
  }
};

static bool aesEcbEncrypt(const uint8_t* key, size_t keyLen, const uint8_t* in, size_t inLen,
                          std::vector<uint8_t>& out) {
  Aes aes;
  if (!aes.setKey(key, keyLen)) return false;
  const size_t pad = 16 - (inLen % 16);
  out.resize(inLen + pad);
  if (inLen) memcpy(out.data(), in, inLen);
  memset(out.data() + inLen, (int)pad, pad);
  for (size_t i = 0; i < out.size(); i += 16) aes.encryptBlock(out.data() + i);
  return true;
}

// Decrypts and strips PKCS7 padding.
static bool aesEcbDecrypt(const uint8_t* key, size_t keyLen, const uint8_t* in, size_t inLen,
                          std::vector<uint8_t>& out) {
  if (inLen == 0 || inLen % 16 != 0) return false;
  Aes aes;
  if (!aes.setKey(key, keyLen)) return false;
  out.assign(in, in + inLen);
  for (size_t i = 0; i < inLen; i += 16) aes.decryptBlock(out.data() + i);
  const uint8_t pad = out.back();
  if (pad < 1 || pad > 16) return false;
  for (size_t i = inLen - pad; i < inLen; i++)
    if (out[i] != pad) return false;
  out.resize(inLen - pad);
  return true;
}

// ------------------------------------------------------------------ RSA (public op only)

static const int BN_MAX_LIMBS = 64;  // up to 2048-bit moduli

// r = (a * b) mod m, all little-endian 32-bit limbs, n limbs each.
static void bnMulMod(uint32_t* r, const uint32_t* a, const uint32_t* b, const uint32_t* m, int n) {
  uint32_t prod[2 * BN_MAX_LIMBS] = {0};
  for (int i = 0; i < n; i++) {
    uint64_t carry = 0;
    for (int j = 0; j < n; j++) {
      uint64_t cur = (uint64_t)a[i] * b[j] + prod[i + j] + carry;
      prod[i + j] = (uint32_t)cur;
      carry = cur >> 32;
    }
    prod[i + n] = (uint32_t)carry;
  }
  // Bit-serial reduction: acc = acc*2 + bit; if acc >= m, acc -= m.
  uint32_t acc[BN_MAX_LIMBS + 1] = {0};
  for (int bit = 2 * n * 32 - 1; bit >= 0; bit--) {
    uint32_t in = (prod[bit / 32] >> (bit % 32)) & 1;
    for (int k = n; k >= 0; k--) acc[k] = (acc[k] << 1) | (k ? acc[k - 1] >> 31 : in);
    bool ge = acc[n] != 0;
    if (!ge) {
      ge = true;
      for (int k = n - 1; k >= 0; k--) {
        if (acc[k] != m[k]) {
          ge = acc[k] > m[k];
          break;
        }
      }
    }
    if (ge) {
      int64_t borrow = 0;
      for (int k = 0; k <= n; k++) {
        int64_t d = (int64_t)acc[k] - (k < n ? m[k] : 0) - borrow;
        borrow = d < 0;
        acc[k] = (uint32_t)d;
      }
    }
  }
  memcpy(r, acc, n * sizeof(uint32_t));
}

static void bnFromBytes(uint32_t* r, int n, const uint8_t* be, size_t len) {
  memset(r, 0, n * sizeof(uint32_t));
  for (size_t i = 0; i < len; i++) {
    size_t pos = len - 1 - i;  // byte significance
    r[pos / 4] |= (uint32_t)be[i] << (8 * (pos % 4));
  }
}

static void bnToBytes(const uint32_t* a, uint8_t* be, size_t len) {
  for (size_t i = 0; i < len; i++) {
    size_t pos = len - 1 - i;
    be[i] = (uint8_t)(a[pos / 4] >> (8 * (pos % 4)));
  }
}

typedef void (*RandomFn)(uint8_t* buf, size_t len);

// RSAES-PKCS1-v1_5 encrypt with e = 65537. Returns ciphertext (modLen bytes) or empty.
static std::vector<uint8_t> rsaEncryptPkcs1(const uint8_t* modulus, size_t modLen,
                                            const uint8_t* msg, size_t msgLen, RandomFn rng) {
  std::vector<uint8_t> out;
  while (modLen && modulus[0] == 0) {
    modulus++;
    modLen--;
  }
  if (modLen < 64 || modLen > BN_MAX_LIMBS * 4 || msgLen > modLen - 11) return out;

  std::vector<uint8_t> em(modLen, 0);
  em[1] = 0x02;
  const size_t psLen = modLen - msgLen - 3;
  rng(em.data() + 2, psLen);
  for (size_t i = 0; i < psLen; i++) {
    while (em[2 + i] == 0) rng(&em[2 + i], 1);
  }
  memcpy(em.data() + 3 + psLen, msg, msgLen);

  const int n = (int)((modLen + 3) / 4);
  uint32_t m[BN_MAX_LIMBS], base[BN_MAX_LIMBS], acc[BN_MAX_LIMBS];
  bnFromBytes(m, n, modulus, modLen);
  bnFromBytes(base, n, em.data(), modLen);
  memcpy(acc, base, sizeof(uint32_t) * n);
  for (int i = 0; i < 16; i++) bnMulMod(acc, acc, acc, m, n);  // base^(2^16)
  bnMulMod(acc, acc, base, m, n);                               // * base = base^65537

  out.resize(modLen);
  bnToBytes(acc, out.data(), modLen);
  return out;
}

static std::string base64Encode(const uint8_t* data, size_t len) {
  static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string s;
  s.reserve((len + 2) / 3 * 4);
  for (size_t i = 0; i < len; i += 3) {
    uint32_t v = (uint32_t)data[i] << 16;
    if (i + 1 < len) v |= (uint32_t)data[i + 1] << 8;
    if (i + 2 < len) v |= data[i + 2];
    s += T[(v >> 18) & 63];
    s += T[(v >> 12) & 63];
    s += i + 1 < len ? T[(v >> 6) & 63] : '=';
    s += i + 2 < len ? T[v & 63] : '=';
  }
  return s;
}

static bool hexToBytes(const char* hex, std::vector<uint8_t>& out) {
  out.clear();
  size_t len = strlen(hex);
  if (len % 2) return false;
  auto nib = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < len; i += 2) {
    int hi = nib(hex[i]), lo = nib(hex[i + 1]);
    if (hi < 0 || lo < 0) return false;
    out.push_back((uint8_t)(hi << 4 | lo));
  }
  return true;
}

}  // namespace aidot_crypto

using aidot_crypto::aesEcbDecrypt;
using aidot_crypto::aesEcbEncrypt;
