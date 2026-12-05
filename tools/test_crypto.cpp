// Host-side test driver for esp32_aidot/aidot_crypto.h (run via test_crypto.py).
#include <cstdio>
#include <cstdlib>
#include <random>
#include "../esp32_aidot/aidot_crypto.h"

static std::mt19937 gen(1234);
static void rng(uint8_t* b, size_t n) { for (size_t i = 0; i < n; i++) b[i] = (uint8_t)gen(); }
static void hex(const std::vector<uint8_t>& v) { for (uint8_t c : v) printf("%02x", c); }

int main(int argc, char** argv) {
  // AES vectors: "AES <keylen> <msglen> <keyhex> <cipherhex>"
  const int keyLens[] = {16, 24, 32};
  const int msgLens[] = {0, 5, 15, 16, 17, 33, 200};
  for (int kl : keyLens) for (int ml : msgLens) {
    std::vector<uint8_t> key(kl), msg(ml), enc, dec;
    rng(key.data(), kl); rng(msg.data(), ml);
    if (!aesEcbEncrypt(key.data(), kl, msg.data(), ml, enc)) return 1;
    if (!aesEcbDecrypt(key.data(), kl, enc.data(), enc.size(), dec) || dec != msg) {
      printf("ROUNDTRIP_FAIL %d %d\n", kl, ml); return 1;
    }
    printf("AES %d ", kl); hex(key); printf(" "); hex(msg); printf(" "); hex(enc); printf("\n");
  }
  // Discovery-style message with the fixed LAN key
  uint8_t dkey[32] = {0}; memcpy(dkey, "T54uednca587", 12);
  const char* js = "{\"protocolVer\":\"2.0.0\",\"service\":\"device\",\"method\":\"devDiscoveryReq\"}";
  std::vector<uint8_t> enc;
  aesEcbEncrypt(dkey, 32, (const uint8_t*)js, strlen(js), enc);
  printf("DISC "); hex(enc); printf("\n");
  // RSA with modulus from argv[1]
  std::vector<uint8_t> mod;
  aidot_crypto::hexToBytes(argv[1], mod);
  const char* pw = "hunter2-Passw0rd!\xc3\xa9";
  for (int i = 0; i < 3; i++) {
    auto c = aidot_crypto::rsaEncryptPkcs1(mod.data(), mod.size(), (const uint8_t*)pw, strlen(pw), rng);
    printf("RSA %s\n", aidot_crypto::base64Encode(c.data(), c.size()).c_str());
  }
  // base64 edge cases
  for (int n = 0; n <= 4; n++) printf("B64 %d %s\n", n, aidot_crypto::base64Encode((const uint8_t*)"abcd", n).c_str());
  return 0;
}
