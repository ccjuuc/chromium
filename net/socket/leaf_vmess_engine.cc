// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// VMess AEAD client (ported from Leaf leaf/src/proxy/vmess). SHAKE128
// permutation adapted from tiny_sha3 by Markku-Juhani O. Saarinen (see
// https://github.com/mjosaarinen/tiny_sha3).

#include "net/socket/leaf_vmess_engine.h"

#include <string.h>

#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <memory>
#include <string_view>
#include <vector>

#include "base/check.h"
#include "base/containers/span.h"
#include "base/time/time.h"
#include "crypto/random.h"
#include "net/base/ip_address.h"
#include "third_party/boringssl/src/include/openssl/aead.h"
#include "third_party/boringssl/src/include/openssl/aes.h"
#include "third_party/boringssl/src/include/openssl/md5.h"
#include "third_party/boringssl/src/include/openssl/mem.h"
#include "third_party/boringssl/src/include/openssl/sha.h"
#include "third_party/zlib/zlib.h"

namespace net::chromium_leaf {
namespace {

#define ROTL64(x, y) (((x) << (y)) | ((x) >> (64 - (y))))
#define KECCAKF_ROUNDS 24

constexpr uint8_t kKdfSaltVmessAead[] = "VMess AEAD KDF";
constexpr uint8_t kKdfSaltAuthIdEnc[] = "AES Auth ID Encryption";
constexpr uint8_t kKdfSaltAeadRespHdrLenKey[] = "AEAD Resp Header Len Key";
constexpr uint8_t kKdfSaltAeadRespHdrLenIv[] = "AEAD Resp Header Len IV";
constexpr uint8_t kKdfSaltAeadRespHdrPayloadKey[] = "AEAD Resp Header Key";
constexpr uint8_t kKdfSaltAeadRespHdrPayloadIv[] = "AEAD Resp Header IV";
constexpr uint8_t kKdfSaltVmessHdrPayloadAeadKey[] = "VMess Header AEAD Key";
constexpr uint8_t kKdfSaltVmessHdrPayloadAeadIv[] = "VMess Header AEAD Nonce";
constexpr uint8_t kKdfSaltVmessHdrLenAeadKey[] =
    "VMess Header AEAD Key_Length";
constexpr uint8_t kKdfSaltVmessHdrLenAeadIv[] =
    "VMess Header AEAD Nonce_Length";

constexpr uint8_t kRequestOptionChunkStream = 0x01;
constexpr uint8_t kRequestOptionChunkMasking = 0x04;
constexpr uint8_t kRequestOptionGlobalPadding = 0x08;
constexpr uint8_t kRequestCommandTcp = 0x01;

constexpr uint32_t kFnvOffsetBasis = 2166136261u;
constexpr uint32_t kFnvPrime = 16777619u;
constexpr char kUuidMd5Literal[] = "c48619fe-8f02-49e0-b9e9-edf763e17e21";

void sha3_keccakf(base::span<uint64_t, 25> st) {
  constexpr std::array<uint64_t, 24> keccakf_rndc = {
      0x0000000000000001, 0x0000000000008082, 0x800000000000808a,
      0x8000000080008000, 0x000000000000808b, 0x0000000080000001,
      0x8000000080008081, 0x8000000000008009, 0x000000000000008a,
      0x0000000000000088, 0x0000000080008009, 0x000000008000000a,
      0x000000008000808b, 0x800000000000008b, 0x8000000000008089,
      0x8000000000008003, 0x8000000000008002, 0x8000000000000080,
      0x000000000000800a, 0x800000008000000a, 0x8000000080008081,
      0x8000000000008080, 0x0000000080000001, 0x8000000080008008};
  constexpr std::array<int, 24> keccakf_rotc = {
      1,  3,  6,  10, 15, 21, 28, 36, 45, 55, 2,  14,
      27, 41, 56, 8,  25, 43, 62, 18, 39, 61, 20, 44};
  constexpr std::array<int, 24> keccakf_piln = {
      10, 7,  11, 17, 18, 3,  5,  16, 8,  21, 24, 4,
      15, 23, 19, 13, 12, 2,  20, 14, 22, 9,  6,  1};
  std::array<uint64_t, 5> bc{};
  for (int r = 0; r < KECCAKF_ROUNDS; r++) {
    for (int i = 0; i < 5; i++) {
      bc[i] = st[i] ^ st[i + 5] ^ st[i + 10] ^ st[i + 15] ^ st[i + 20];
    }
    for (int i = 0; i < 5; i++) {
      uint64_t t = bc[(i + 4) % 5] ^ ROTL64(bc[(i + 1) % 5], 1);
      for (int j = 0; j < 25; j += 5) {
        st[j + i] ^= t;
      }
    }
    uint64_t t = st[1];
    for (int i = 0; i < 24; i++) {
      int j = keccakf_piln[i];
      bc[0] = st[j];
      st[j] = ROTL64(t, keccakf_rotc[i]);
      t = bc[0];
    }
    for (int j = 0; j < 25; j += 5) {
      for (int i = 0; i < 5; i++) {
        bc[i] = st[j + i];
      }
      for (int i = 0; i < 5; i++) {
        st[j + i] ^= (~bc[(i + 1) % 5]) & bc[(i + 2) % 5];
      }
    }
    st[0] ^= keccakf_rndc[r];
  }
}

struct sha3_ctx_t {
  std::array<uint64_t, 25> q{};
  int pt = 0;
  int rsiz = 0;
  int mdlen = 0;
};

void sha3_init_shake128(sha3_ctx_t* c) {
  c->q.fill(0);
  c->mdlen = 16;
  c->rsiz = 200 - 2 * c->mdlen;
  c->pt = 0;
}

void sha3_update(sha3_ctx_t* c, base::span<const uint8_t> data) {
  base::span<uint8_t> st_b = base::as_writable_bytes(base::span(c->q));
  int j = c->pt;
  for (uint8_t byte : data) {
    st_b[static_cast<size_t>(j++)] ^= byte;
    if (j >= c->rsiz) {
      sha3_keccakf(base::span(c->q));
      j = 0;
    }
  }
  c->pt = j;
}

void shake128_xof(sha3_ctx_t* c) {
  base::span<uint8_t> st_b = base::as_writable_bytes(base::span(c->q));
  st_b[static_cast<size_t>(c->pt)] ^= 0x1F;
  st_b[static_cast<size_t>(c->rsiz - 1)] ^= 0x80;
  sha3_keccakf(base::span(c->q));
  c->pt = 0;
}

void shake128_read(sha3_ctx_t* c, base::span<uint8_t> out) {
  base::span<uint8_t> st_b = base::as_writable_bytes(base::span(c->q));
  int j = c->pt;
  for (uint8_t& byte : out) {
    if (j >= c->rsiz) {
      sha3_keccakf(base::span(c->q));
      j = 0;
    }
    byte = st_b[static_cast<size_t>(j++)];
  }
  c->pt = j;
}

// --- VMess AEAD KDF (matches v2fly v2ray-core proxy/vmess/aead/kdf.go) ---

class VmessPrimHash {
 public:
  virtual ~VmessPrimHash() = default;
  virtual void Reset() = 0;
  virtual void Update(base::span<const uint8_t> data) = 0;
  virtual void SumInto(base::span<uint8_t> out) = 0;
  virtual size_t DigestSize() const = 0;
};

class VmessSha256Hash : public VmessPrimHash {
 public:
  void Reset() override { SHA256_Init(&ctx_); }
  void Update(base::span<const uint8_t> data) override {
    SHA256_Update(&ctx_, data.data(), data.size());
  }
  void SumInto(base::span<uint8_t> out) override {
    CHECK_EQ(out.size(), 32u);
    SHA256_Final(out.data(), &ctx_);
  }
  size_t DigestSize() const override { return 32; }

 private:
  SHA256_CTX ctx_{};
};

// crypto/hmac behavior used by v2ray nested KDF: New(h parent.Create, key).
class VmessGoHmac : public VmessPrimHash {
 public:
  VmessGoHmac(std::function<std::unique_ptr<VmessPrimHash>()> h,
              base::span<const uint8_t> key)
      : h_factory_(std::move(h)), key_(key.begin(), key.end()) {
    static constexpr size_t kBlock = 64;
    if (key_.size() > kBlock) {
      auto tmp = h_factory_();
      tmp->Reset();
      tmp->Update(base::span(key_));
      std::array<uint8_t, 32> digest{};
      tmp->SumInto(base::span(digest));
      key_.assign(digest.begin(), digest.end());
    }
    ipad_.fill(0x36);
    opad_.fill(0x5c);
    for (size_t i = 0; i < key_.size(); ++i) {
      ipad_[i] ^= key_[i];
      opad_[i] ^= key_[i];
    }
    Reset();
  }

  void Reset() override {
    inner_ = h_factory_();
    outer_ = h_factory_();
    inner_->Reset();
    outer_->Reset();
    inner_->Update(base::span(ipad_));
  }

  void Update(base::span<const uint8_t> data) override { inner_->Update(data); }

  void SumInto(base::span<uint8_t> out) override {
    CHECK_EQ(out.size(), DigestSize());
    std::array<uint8_t, 32> inner_digest{};
    inner_->SumInto(base::span(inner_digest));
    outer_->Reset();
    outer_->Update(base::span(opad_));
    outer_->Update(base::span(inner_digest));
    outer_->SumInto(out);
  }

  size_t DigestSize() const override { return 32; }

 private:
  std::function<std::unique_ptr<VmessPrimHash>()> h_factory_;
  std::vector<uint8_t> key_;
  std::array<uint8_t, 64> ipad_{};
  std::array<uint8_t, 64> opad_{};
  std::unique_ptr<VmessPrimHash> inner_;
  std::unique_ptr<VmessPrimHash> outer_;
};

std::function<std::unique_ptr<VmessPrimHash>()> VmessAeadKdfBuildFactory(
    const std::vector<base::span<const uint8_t>>& path,
    size_t depth) {
  const base::span<const uint8_t> kRoot =
      base::span(kKdfSaltVmessAead).first(sizeof(kKdfSaltVmessAead) - 1);
  if (depth == 0) {
    return [kRoot]() {
      return std::make_unique<VmessGoHmac>(
          []() { return std::make_unique<VmessSha256Hash>(); }, kRoot);
    };
  }
  std::function<std::unique_ptr<VmessPrimHash>()> inner =
      VmessAeadKdfBuildFactory(path, depth - 1);
  base::span<const uint8_t> seg = path[depth - 1];
  return [inner, seg]() {
    return std::make_unique<VmessGoHmac>(inner, seg);
  };
}

void VmessAeadKdf(base::span<const uint8_t> key,
                  const std::vector<base::span<const uint8_t>>& path,
                  base::span<uint8_t, 32> out) {
  CHECK(!path.empty());
  std::unique_ptr<VmessPrimHash> h =
      VmessAeadKdfBuildFactory(path, path.size())();
  h->Reset();
  h->Update(key);
  h->SumInto(out);
}

void VmessAeadKdf16(base::span<const uint8_t> key,
                    const std::vector<base::span<const uint8_t>>& path,
                    base::span<uint8_t, 16> out) {
  std::array<uint8_t, 32> full{};
  VmessAeadKdf(key, path, full);
  out.copy_from(base::span(full).first<16>());
}

struct LeafVmessShakeMask {
  sha3_ctx_t ctx{};

  explicit LeafVmessShakeMask(base::span<const uint8_t> nonce) {
    sha3_init_shake128(&ctx);
    sha3_update(&ctx, nonce);
    shake128_xof(&ctx);
  }

  uint16_t NextMaskU16() {
    std::array<uint8_t, 2> b{};
    shake128_read(&ctx, b);
    return (static_cast<uint16_t>(b[0]) << 8) | b[1];
  }

  uint16_t DecodeLength(base::span<const uint8_t> wire2) {
    CHECK_GE(wire2.size(), 2u);
    uint16_t mask = NextMaskU16();
    uint16_t w =
        (static_cast<uint16_t>(wire2[0]) << 8) | static_cast<uint16_t>(wire2[1]);
    return mask ^ w;
  }

  void EncodeLength(uint16_t payload_len, base::span<uint8_t, 2> wire2) {
    uint16_t mask = NextMaskU16();
    uint16_t enc = mask ^ payload_len;
    wire2[0] = static_cast<uint8_t>(enc >> 8);
    wire2[1] = static_cast<uint8_t>(enc & 0xff);
  }

  uint16_t NextPaddingLen() { return NextMaskU16() % 64; }
};

}  // namespace

bool LeafVmessBuildClientRequest(
    const std::array<uint8_t, 16>& uuid,
    std::string_view dest_host,
    uint16_t dest_port,
    std::string_view security_cipher_name,
    std::vector<uint8_t>* handshake_out,
    VmessSessionMaterial* session_out) {
  if (!handshake_out || !session_out || dest_host.empty()) {
    return false;
  }
  handshake_out->clear();

  std::string cipher(security_cipher_name);
  for (char& c : cipher) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  VmessSecurityCipher sec = VmessSecurityCipher::kChacha20Poly1305;
  if (cipher == "aes-128-gcm") {
    sec = VmessSecurityCipher::kAes128Gcm;
  } else if (cipher == "chacha20-poly1305" ||
             cipher == "chacha20-ietf-poly1305") {
    sec = VmessSecurityCipher::kChacha20Poly1305;
  } else if (!cipher.empty()) {
    return false;
  }

  VmessSessionMaterial sess;
  crypto::RandBytes(sess.request_body_key);
  crypto::RandBytes(sess.request_body_iv);
  sess.response_header = 0;
  crypto::RandBytes(base::byte_span_from_ref(sess.response_header));
  sess.security = sec;

  SHA256_CTX s256;
  SHA256_Init(&s256);
  SHA256_Update(&s256, sess.request_body_key.data(), 16);
  std::array<uint8_t, 32> rk_full{};
  SHA256_Final(rk_full.data(), &s256);
  base::span(sess.response_body_key).copy_from(base::span(rk_full).first<16>());

  SHA256_Init(&s256);
  SHA256_Update(&s256, sess.request_body_iv.data(), 16);
  std::array<uint8_t, 32> riv_full{};
  SHA256_Final(riv_full.data(), &s256);
  base::span(sess.response_body_iv).copy_from(base::span(riv_full).first<16>());

  std::array<uint8_t, 16> header_key{};
  MD5_CTX md5;
  MD5_Init(&md5);
  MD5_Update(&md5, uuid.data(), 16);
  MD5_Update(&md5, kUuidMd5Literal, strlen(kUuidMd5Literal));
  MD5_Final(header_key.data(), &md5);

  std::vector<uint8_t> plain;
  plain.push_back(1);
  plain.insert(plain.end(), sess.request_body_iv.begin(),
               sess.request_body_iv.end());
  plain.insert(plain.end(), sess.request_body_key.begin(),
               sess.request_body_key.end());
  plain.push_back(sess.response_header);
  uint8_t option = kRequestOptionChunkStream | kRequestOptionChunkMasking |
                   kRequestOptionGlobalPadding;
  plain.push_back(option);
  uint8_t padding_len = 0;
  crypto::RandBytes(base::byte_span_from_ref(padding_len));
  padding_len = static_cast<uint8_t>(padding_len % 16);
  plain.push_back(static_cast<uint8_t>((padding_len << 4) |
                                        static_cast<unsigned>(sec)));
  plain.push_back(0);
  plain.push_back(kRequestCommandTcp);

  IPAddress ip;
  if (ip.AssignFromIPLiteral(dest_host)) {
    if (ip.IsIPv4()) {
      plain.push_back(static_cast<uint8_t>(dest_port >> 8));
      plain.push_back(static_cast<uint8_t>(dest_port & 0xff));
      plain.push_back(1);
      plain.insert(plain.end(), ip.bytes().begin(), ip.bytes().end());
    } else {
      plain.push_back(static_cast<uint8_t>(dest_port >> 8));
      plain.push_back(static_cast<uint8_t>(dest_port & 0xff));
      plain.push_back(3);
      plain.insert(plain.end(), ip.bytes().begin(), ip.bytes().end());
    }
  } else {
    if (dest_host.size() > 255) {
      return false;
    }
    plain.push_back(static_cast<uint8_t>(dest_port >> 8));
    plain.push_back(static_cast<uint8_t>(dest_port & 0xff));
    plain.push_back(2);
    plain.push_back(static_cast<uint8_t>(dest_host.size()));
    plain.insert(plain.end(), dest_host.begin(), dest_host.end());
  }

  if (padding_len) {
    std::vector<uint8_t> pad(padding_len);
    crypto::RandBytes(pad);
    plain.insert(plain.end(), pad.begin(), pad.end());
  }

  uint32_t fnv = kFnvOffsetBasis;
  for (size_t i = 0; i < plain.size(); ++i) {
    fnv ^= plain[i];
    fnv *= kFnvPrime;
  }
  plain.push_back(static_cast<uint8_t>(fnv >> 24));
  plain.push_back(static_cast<uint8_t>(fnv >> 16));
  plain.push_back(static_cast<uint8_t>(fnv >> 8));
  plain.push_back(static_cast<uint8_t>(fnv & 0xff));

  const base::span<const uint8_t, 16> uuid_key(header_key);

  int64_t ts = static_cast<int64_t>(base::Time::Now().ToTimeT());
  std::array<uint8_t, 16> auth_raw{};
  for (int i = 0; i < 8; ++i) {
    auth_raw[i] = static_cast<uint8_t>(
        (static_cast<uint64_t>(ts) >> (56 - 8 * i)) & 0xff);
  }
  crypto::RandBytes(base::span(auth_raw).subspan(8u, 4u));
  uint32_t c = crc32(0L, auth_raw.data(), 12);
  auth_raw[12] = static_cast<uint8_t>(c >> 24);
  auth_raw[13] = static_cast<uint8_t>(c >> 16);
  auth_raw[14] = static_cast<uint8_t>(c >> 8);
  auth_raw[15] = static_cast<uint8_t>(c & 0xff);

  std::array<uint8_t, 16> aes_key{};
  VmessAeadKdf16(
      uuid_key,
      {base::span(kKdfSaltAuthIdEnc).first(sizeof(kKdfSaltAuthIdEnc) - 1)},
      aes_key);
  AES_KEY ak;
  AES_set_encrypt_key(aes_key.data(), 128, &ak);
  AES_encrypt(auth_raw.data(), auth_raw.data(), &ak);

  std::array<uint8_t, 8> conn_nonce{};
  crypto::RandBytes(conn_nonce);

  uint16_t payload_len_u16 = static_cast<uint16_t>(plain.size());
  std::array<uint8_t, 2> len_plain = {
      static_cast<uint8_t>(payload_len_u16 >> 8),
      static_cast<uint8_t>(payload_len_u16 & 0xff)};

  std::array<uint8_t, 16> k_len_key{};
  VmessAeadKdf16(
      uuid_key,
      {base::span(kKdfSaltVmessHdrLenAeadKey)
           .first(sizeof(kKdfSaltVmessHdrLenAeadKey) - 1),
       base::span(auth_raw), base::span(conn_nonce)},
      k_len_key);
  std::array<uint8_t, 32> k_len_iv{};
  VmessAeadKdf(
      uuid_key,
      {base::span(kKdfSaltVmessHdrLenAeadIv)
           .first(sizeof(kKdfSaltVmessHdrLenAeadIv) - 1),
       base::span(auth_raw), base::span(conn_nonce)},
      k_len_iv);

  EVP_AEAD_CTX len_ctx;
  EVP_AEAD_CTX_zero(&len_ctx);
  const EVP_AEAD* len_aead = EVP_aead_aes_128_gcm();
  if (!EVP_AEAD_CTX_init(&len_ctx, len_aead, k_len_key.data(), 16,
                         EVP_AEAD_DEFAULT_TAG_LENGTH, nullptr)) {
    return false;
  }
  size_t len_ct_len = 0;
  std::vector<uint8_t> len_ct(2 + EVP_AEAD_max_overhead(len_aead));
  if (!EVP_AEAD_CTX_seal(&len_ctx, len_ct.data(), &len_ct_len, len_ct.size(),
                         k_len_iv.data(), 12, len_plain.data(), len_plain.size(),
                         auth_raw.data(), auth_raw.size())) {
    EVP_AEAD_CTX_cleanup(&len_ctx);
    return false;
  }
  EVP_AEAD_CTX_cleanup(&len_ctx);

  std::array<uint8_t, 16> k_hdr_key{};
  VmessAeadKdf16(
      uuid_key,
      {base::span(kKdfSaltVmessHdrPayloadAeadKey)
           .first(sizeof(kKdfSaltVmessHdrPayloadAeadKey) - 1),
       base::span(auth_raw), base::span(conn_nonce)},
      k_hdr_key);
  std::array<uint8_t, 32> k_hdr_iv{};
  VmessAeadKdf(
      uuid_key,
      {base::span(kKdfSaltVmessHdrPayloadAeadIv)
           .first(sizeof(kKdfSaltVmessHdrPayloadAeadIv) - 1),
       base::span(auth_raw), base::span(conn_nonce)},
      k_hdr_iv);

  EVP_AEAD_CTX hdr_ctx;
  EVP_AEAD_CTX_zero(&hdr_ctx);
  if (!EVP_AEAD_CTX_init(&hdr_ctx, EVP_aead_aes_128_gcm(), k_hdr_key.data(), 16,
                         EVP_AEAD_DEFAULT_TAG_LENGTH, nullptr)) {
    return false;
  }
  size_t hdr_ct_len = 0;
  std::vector<uint8_t> hdr_ct(plain.size() + EVP_AEAD_max_overhead(
                                                 EVP_aead_aes_128_gcm()));
  if (!EVP_AEAD_CTX_seal(&hdr_ctx, hdr_ct.data(), &hdr_ct_len, hdr_ct.size(),
                         k_hdr_iv.data(), 12, plain.data(), plain.size(),
                         auth_raw.data(), auth_raw.size())) {
    EVP_AEAD_CTX_cleanup(&hdr_ctx);
    return false;
  }
  EVP_AEAD_CTX_cleanup(&hdr_ctx);

  handshake_out->reserve(16 + len_ct_len + 8 + hdr_ct_len);
  handshake_out->insert(handshake_out->end(), auth_raw.begin(), auth_raw.end());
  handshake_out->insert(handshake_out->end(), len_ct.begin(),
                        len_ct.begin() + len_ct_len);
  handshake_out->insert(handshake_out->end(), conn_nonce.begin(),
                        conn_nonce.end());
  handshake_out->insert(handshake_out->end(), hdr_ct.begin(),
                        hdr_ct.begin() + hdr_ct_len);

  *session_out = sess;
  return true;
}

namespace {

// Compact once per append, only after consuming at least half of the buffer.
void CompactBuffer(std::vector<uint8_t>& buffer, size_t& offset) {
  if (offset != 0 && offset >= buffer.size() - offset) {
    buffer.erase(buffer.begin(), buffer.begin() + offset);
    offset = 0;
  }
}

bool OpenResponseHeaderBlock(base::span<uint8_t> block,
                             base::span<const uint8_t> key,
                             base::span<const uint8_t> iv,
                             base::span<const uint8_t> key_salt,
                             base::span<const uint8_t> iv_salt,
                             size_t* plain_length) {
  std::array<uint8_t, 16> header_key;
  std::array<uint8_t, 32> header_iv;
  VmessAeadKdf16(key, {key_salt}, header_key);
  VmessAeadKdf(iv, {iv_salt}, header_iv);

  bssl::ScopedEVP_AEAD_CTX ctx;
  return EVP_AEAD_CTX_init(ctx.get(), EVP_aead_aes_128_gcm(), header_key.data(),
                           header_key.size(), EVP_AEAD_DEFAULT_TAG_LENGTH,
                           nullptr) &&
         EVP_AEAD_CTX_open(ctx.get(), block.data(), plain_length, block.size(),
                           header_iv.data(), 12, block.data(), block.size(),
                           nullptr, 0);
}

}  // namespace

struct LeafVmessStreamEngine::BodyCipher {
  BodyCipher(VmessSecurityCipher security,
             base::span<const uint8_t, 16> key,
             base::span<const uint8_t, 16> iv)
      : mask(iv) {
    base::span(nonce).copy_from(iv.first<12>());
    if (security == VmessSecurityCipher::kAes128Gcm) {
      initialized =
          EVP_AEAD_CTX_init(ctx.get(), EVP_aead_aes_128_gcm(), key.data(),
                            key.size(), EVP_AEAD_DEFAULT_TAG_LENGTH, nullptr);
    } else {
      std::array<uint8_t, 32> key_material;
      const auto first_half = base::span(key_material).first<16>();
      MD5(key.data(), key.size(), first_half.data());
      MD5(first_half.data(), first_half.size(),
          base::span(key_material).last<16>().data());
      initialized = EVP_AEAD_CTX_init(ctx.get(), EVP_aead_chacha20_poly1305(),
                                      key_material.data(), key_material.size(),
                                      EVP_AEAD_DEFAULT_TAG_LENGTH, nullptr);
      OPENSSL_cleanse(key_material.data(), key_material.size());
    }
  }

  bool CanProcessNextChunk() const {
    return initialized && chunk_count <= std::numeric_limits<uint16_t>::max();
  }

  const std::array<uint8_t, 12>& NextNonce() {
    CHECK(CanProcessNextChunk());
    nonce[0] = static_cast<uint8_t>(chunk_count >> 8);
    nonce[1] = static_cast<uint8_t>(chunk_count);
    ++chunk_count;
    return nonce;
  }

  LeafVmessShakeMask mask;
  bssl::ScopedEVP_AEAD_CTX ctx;

 private:
  std::array<uint8_t, 12> nonce;
  // The wire nonce has a 16-bit counter. The extra state detects exhaustion
  // before rolling the nonce back to zero with the same key and IV.
  uint32_t chunk_count = 0;
  bool initialized = false;
};

LeafVmessStreamEngine::LeafVmessStreamEngine(VmessSessionMaterial session)
    : session_(session),
      encoder_(std::make_unique<BodyCipher>(session.security,
                                            session.request_body_key,
                                            session.request_body_iv)),
      decoder_(std::make_unique<BodyCipher>(session.security,
                                            session.response_body_key,
                                            session.response_body_iv)) {}

LeafVmessStreamEngine::~LeafVmessStreamEngine() = default;

bool LeafVmessStreamEngine::DecryptResponseHeader() {
  auto available = base::span(rx_queue_).subspan(rx_offset_);
  if (!response_header_length_) {
    constexpr size_t kEncryptedLengthSize = 2 + kTagLen;
    if (available.size() < kEncryptedLengthSize) {
      return false;
    }
    const auto length_block = available.first<kEncryptedLengthSize>();
    size_t length_size = 0;
    if (!OpenResponseHeaderBlock(
            length_block, session_.response_body_key, session_.response_body_iv,
            base::span_from_cstring(kKdfSaltAeadRespHdrLenKey),
            base::span_from_cstring(kKdfSaltAeadRespHdrLenIv), &length_size) ||
        length_size != 2) {
      read_failed_ = true;
      return false;
    }
    response_header_length_ =
        (static_cast<size_t>(length_block[0]) << 8) | length_block[1];
    rx_offset_ += kEncryptedLengthSize;
    available = available.subspan<kEncryptedLengthSize>();
  }

  const size_t header_size = *response_header_length_ + kTagLen;
  if (available.size() < header_size) {
    return false;
  }
  const auto header_block = available.first(header_size);
  size_t plain_length = 0;
  if (!OpenResponseHeaderBlock(
          header_block, session_.response_body_key, session_.response_body_iv,
          base::span_from_cstring(kKdfSaltAeadRespHdrPayloadKey),
          base::span_from_cstring(kKdfSaltAeadRespHdrPayloadIv),
          &plain_length) ||
      plain_length == 0 || header_block[0] != session_.response_header) {
    read_failed_ = true;
    return false;
  }

  rx_offset_ += header_size;
  response_header_done_ = true;
  return true;
}

bool LeafVmessStreamEngine::FeedCipherText(base::span<const uint8_t> data,
                                           std::vector<uint8_t>* out_plain) {
  if (read_failed_) {
    return false;
  }
  CompactBuffer(rx_queue_, rx_offset_);
  rx_queue_.insert(rx_queue_.end(), data.begin(), data.end());
  if (!response_header_done_ && !DecryptResponseHeader()) {
    return !read_failed_;
  }

  while (true) {
    auto available = base::span(rx_queue_).subspan(rx_offset_);
    if (!chunk_length_) {
      if (available.empty()) {
        return true;
      }
      if (!decoder_->CanProcessNextChunk()) {
        read_failed_ = true;
        return false;
      }
      if (available.size() < 2) {
        return true;
      }
      // The peer consumes the SHAKE stream in this order for every chunk.
      chunk_padding_ = decoder_->mask.NextPaddingLen();
      chunk_length_ = decoder_->mask.DecodeLength(available.first<2>());
      if (*chunk_length_ < kTagLen + chunk_padding_) {
        read_failed_ = true;
        return false;
      }
      rx_offset_ += 2;
      available = available.subspan<2>();
    }

    if (available.size() < *chunk_length_) {
      return true;
    }
    const auto cipher = available.first(*chunk_length_ - chunk_padding_);
    const auto& nonce = decoder_->NextNonce();
    size_t plain_length = 0;
    if (!EVP_AEAD_CTX_open(decoder_->ctx.get(), cipher.data(), &plain_length,
                           cipher.size() - kTagLen, nonce.data(), nonce.size(),
                           cipher.data(), cipher.size(), nullptr, 0)) {
      read_failed_ = true;
      return false;
    }
    const auto plain = cipher.first(plain_length);
    out_plain->insert(out_plain->end(), plain.begin(), plain.end());
    rx_offset_ += *chunk_length_;
    chunk_length_.reset();
  }
}

void LeafVmessStreamEngine::QueuePlainText(base::span<const uint8_t> data) {
  if (!write_failed_) {
    CompactBuffer(tx_plain_, tx_offset_);
    tx_plain_.insert(tx_plain_.end(), data.begin(), data.end());
  }
}

bool LeafVmessStreamEngine::ProduceCipherText(
    std::vector<uint8_t>* out_cipher) {
  out_cipher->clear();
  if (write_failed_) {
    return false;
  }
  if (tx_offset_ == tx_plain_.size()) {
    return true;
  }
  if (!encoder_->CanProcessNextChunk()) {
    write_failed_ = true;
    return false;
  }

  const size_t padding_size = encoder_->mask.NextPaddingLen();
  const size_t max_plain_size = kMaxPayload - kTagLen - padding_size;
  const size_t take = std::min(tx_plain_.size() - tx_offset_, max_plain_size);
  const auto plain = base::span(tx_plain_).subspan(tx_offset_, take);
  const size_t cipher_length = take + kTagLen;
  const size_t payload_length = cipher_length + padding_size;
  out_cipher->resize(2 + payload_length);
  const auto frame = base::span(*out_cipher);
  encoder_->mask.EncodeLength(static_cast<uint16_t>(payload_length),
                              frame.first<2>());
  const auto cipher = frame.subspan(2u, cipher_length);
  const auto& nonce = encoder_->NextNonce();
  size_t sealed_length = 0;
  if (!EVP_AEAD_CTX_seal(encoder_->ctx.get(), cipher.data(), &sealed_length,
                         cipher.size(), nonce.data(), nonce.size(),
                         plain.data(), plain.size(), nullptr, 0) ||
      sealed_length != cipher_length) {
    out_cipher->clear();
    write_failed_ = true;
    return false;
  }
  if (padding_size != 0) {
    crypto::RandBytes(frame.last(padding_size));
  }

  tx_offset_ += take;
  return true;
}

}  // namespace net::chromium_leaf
