// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "net/socket/leaf_vmess_engine.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "base/check.h"
#include "base/check_op.h"
#include "base/containers/span.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/boringssl/src/include/openssl/aead.h"
#include "third_party/boringssl/src/include/openssl/md5.h"

namespace net::chromium_leaf {
namespace {

constexpr std::array<uint8_t, 16> kBodyKey = {
    0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
    0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f};
constexpr std::array<uint8_t, 16> kBodyIv = {0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5,
                                             0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab,
                                             0xac, 0xad, 0xae, 0xaf};
constexpr uint8_t kResponseHeader = 0x5a;
constexpr size_t kTagSize = 16;
constexpr size_t kMaxChunkSize = 0x4000;
constexpr uint32_t kMaxChunkCount = 65536;

struct FrameMask {
  uint16_t padding;
  uint16_t length;
};

// Big-endian words from Python hashlib.shake_128(kBodyIv). Adjacent words
// supply the padding length and the length mask, respectively.
constexpr std::array<FrameMask, 4> kMasks = {
    {{0x4efd, 0x39db}, {0x34af, 0xe43d}, {0xab23, 0x5772}, {0x8ff5, 0xd680}}};
constexpr FrameMask kLastMask = {0x41b4, 0xb8db};
constexpr FrameMask kExhaustedMask = {0xe92d, 0xf729};

VmessSessionMaterial MakeMaterial(VmessSecurityCipher security) {
  return {.request_body_key = kBodyKey,
          .request_body_iv = kBodyIv,
          .response_body_key = kBodyKey,
          .response_body_iv = kBodyIv,
          .response_header = kResponseHeader,
          .security = security};
}

std::array<uint8_t, 12> BodyNonce(uint16_t sequence) {
  std::array<uint8_t, 12> nonce;
  base::span(nonce).copy_from(base::span(kBodyIv).first<12>());
  nonce[0] = static_cast<uint8_t>(sequence >> 8);
  nonce[1] = static_cast<uint8_t>(sequence);
  return nonce;
}

void InitBodyCipher(EVP_AEAD_CTX* ctx, VmessSecurityCipher security) {
  if (security == VmessSecurityCipher::kAes128Gcm) {
    CHECK(EVP_AEAD_CTX_init(ctx, EVP_aead_aes_128_gcm(), kBodyKey.data(),
                            kBodyKey.size(), kTagSize, nullptr));
    return;
  }
  std::array<uint8_t, MD5_DIGEST_LENGTH> md5;
  std::array<uint8_t, 2 * MD5_DIGEST_LENGTH> key;
  MD5(kBodyKey.data(), kBodyKey.size(), md5.data());
  base::span(key).first<MD5_DIGEST_LENGTH>().copy_from(md5);
  MD5(md5.data(), md5.size(), base::span(key).last<MD5_DIGEST_LENGTH>().data());
  CHECK(EVP_AEAD_CTX_init(ctx, EVP_aead_chacha20_poly1305(), key.data(),
                          key.size(), kTagSize, nullptr));
}

void SealBlock(const EVP_AEAD_CTX* ctx,
               base::span<const uint8_t> nonce,
               base::span<const uint8_t> plain,
               base::span<uint8_t> cipher) {
  size_t length = 0;
  CHECK(EVP_AEAD_CTX_seal(ctx, cipher.data(), &length, cipher.size(),
                          nonce.data(), nonce.size(), plain.data(),
                          plain.size(), nullptr, 0));
  CHECK_EQ(length, cipher.size());
}

std::vector<uint8_t> SealHeaderBlock(base::span<const uint8_t> key,
                                     base::span<const uint8_t> nonce,
                                     base::span<const uint8_t> plain) {
  bssl::ScopedEVP_AEAD_CTX ctx;
  CHECK(EVP_AEAD_CTX_init(ctx.get(), EVP_aead_aes_128_gcm(), key.data(),
                          key.size(), kTagSize, nullptr));
  std::vector<uint8_t> wire(plain.size() + kTagSize);
  SealBlock(ctx.get(), nonce, plain, wire);
  return wire;
}

std::vector<uint8_t> MakeResponseHeader() {
  // Derived separately with nested HMAC-SHA256 over kBodyKey and kBodyIv,
  // using the VMess response length and payload labels.
  constexpr uint8_t kLengthKey[] = {0x41, 0xc8, 0x7c, 0x75, 0x1f, 0x51,
                                    0xd9, 0xcd, 0x0e, 0x1e, 0x86, 0x00,
                                    0xa5, 0xbc, 0xcf, 0x6d};
  constexpr uint8_t kLengthNonce[] = {0x3d, 0x60, 0x47, 0x29, 0x36, 0x4b,
                                      0x57, 0xf9, 0x26, 0x39, 0x74, 0x01};
  constexpr uint8_t kHeaderKey[] = {0xcc, 0x88, 0x77, 0x0f, 0xda, 0x3a,
                                    0x78, 0x7f, 0xa5, 0xab, 0x48, 0x1f,
                                    0xda, 0xc0, 0x4a, 0xf1};
  constexpr uint8_t kHeaderNonce[] = {0x3e, 0xda, 0xa6, 0xa1, 0xf2, 0xde,
                                      0x63, 0xb3, 0xad, 0x7e, 0x9c, 0x93};
  constexpr uint8_t kLength[] = {0, 4};
  constexpr uint8_t kHeader[] = {kResponseHeader, 0, 0, 0};
  auto result = SealHeaderBlock(kLengthKey, kLengthNonce, kLength);
  const auto payload = SealHeaderBlock(kHeaderKey, kHeaderNonce, kHeader);
  result.insert(result.end(), payload.begin(), payload.end());
  return result;
}

std::vector<uint8_t> MakeFrame(const EVP_AEAD_CTX* ctx,
                               uint16_t sequence,
                               FrameMask mask,
                               base::span<const uint8_t> plaintext) {
  const size_t cipher_size = plaintext.size() + kTagSize;
  const size_t payload_size = cipher_size + mask.padding % 64;
  const auto wire_size = static_cast<uint16_t>(payload_size ^ mask.length);
  std::vector<uint8_t> frame(2 + payload_size, 0x3f);
  frame[0] = static_cast<uint8_t>(wire_size >> 8);
  frame[1] = static_cast<uint8_t>(wire_size);
  SealBlock(ctx, BodyNonce(sequence), plaintext,
            base::span(frame).subspan(2u, cipher_size));
  return frame;
}

void CheckFrame(const EVP_AEAD_CTX* ctx,
                uint16_t sequence,
                FrameMask mask,
                base::span<const uint8_t> expected_plain,
                base::span<const uint8_t> frame) {
  ASSERT_GE(frame.size(), 2u);
  const size_t length =
      (static_cast<size_t>(frame[0]) << 8 | frame[1]) ^ mask.length;
  ASSERT_EQ(length, frame.size() - 2);
  ASSERT_EQ(length, expected_plain.size() + kTagSize + mask.padding % 64);
  EXPECT_LE(length, kMaxChunkSize);
  const auto cipher = frame.subspan(2u, expected_plain.size() + kTagSize);
  std::vector<uint8_t> plain(expected_plain.size());
  size_t plain_size = 0;
  const auto nonce = BodyNonce(sequence);
  ASSERT_TRUE(EVP_AEAD_CTX_open(ctx, plain.data(), &plain_size, plain.size(),
                                nonce.data(), nonce.size(), cipher.data(),
                                cipher.size(), nullptr, 0));
  EXPECT_EQ(plain_size, expected_plain.size());
  EXPECT_TRUE(std::ranges::equal(plain, expected_plain));
}

class LeafVmessStreamEngineTest
    : public testing::TestWithParam<VmessSecurityCipher> {};

TEST_P(LeafVmessStreamEngineTest, SealsFramesForIndependentReader) {
  auto material = MakeMaterial(GetParam());
  material.response_body_key.fill(0x36);
  material.response_body_iv.fill(0xc9);
  LeafVmessStreamEngine engine(material);
  bssl::ScopedEVP_AEAD_CTX reference;
  InitBodyCipher(reference.get(), GetParam());
  std::vector<uint8_t> wire;
  std::vector<uint8_t> plain(2 * kMaxChunkSize + 91);
  for (size_t i = 0; i < plain.size(); ++i) {
    plain[i] = static_cast<uint8_t>(i % 251);
  }

  // Additional writes can arrive while the engine has unconsumed input.
  const auto input = base::span(plain);
  engine.QueuePlainText(input.first(2 * kMaxChunkSize));
  size_t offset = 0;
  for (uint16_t i = 0; i < 3; ++i) {
    ASSERT_TRUE(engine.ProduceCipherText(&wire));
    const size_t count =
        std::min(plain.size() - offset,
                 kMaxChunkSize - kTagSize - kMasks[i].padding % 64);
    CheckFrame(reference.get(), i, kMasks[i], input.subspan(offset, count),
               wire);
    offset += count;
    if (i == 1) {
      engine.QueuePlainText(input.subspan(2 * kMaxChunkSize));
    }
  }
  EXPECT_EQ(offset, plain.size());
  EXPECT_TRUE(engine.ProduceCipherText(&wire));
  EXPECT_TRUE(wire.empty());
}

TEST_P(LeafVmessStreamEngineTest, OpensFragmentedFramesFromIndependentWriter) {
  auto material = MakeMaterial(GetParam());
  material.request_body_key.fill(0x36);
  material.request_body_iv.fill(0xc9);
  LeafVmessStreamEngine engine(material);
  bssl::ScopedEVP_AEAD_CTX reference;
  InitBodyCipher(reference.get(), GetParam());

  std::vector<uint8_t> plain;
  const auto header = MakeResponseHeader();
  for (uint8_t ch : header) {
    ASSERT_TRUE(engine.FeedCipherText(base::span_from_ref(ch), &plain));
    EXPECT_TRUE(plain.empty());
  }
  ASSERT_TRUE(engine.response_header_done());
  EXPECT_FALSE(engine.HasPartialResponse());

  const auto empty = MakeFrame(reference.get(), 0, kMasks[0], {});
  const std::vector<uint8_t> full(
      kMaxChunkSize - kTagSize - kMasks[1].padding % 64, 0x6a);
  const auto full_frame = MakeFrame(reference.get(), 1, kMasks[1], full);
  constexpr uint8_t kTail[] = {0xa4, 0x5b};
  const auto tail = MakeFrame(reference.get(), 2, kMasks[2], kTail);

  ASSERT_TRUE(engine.FeedCipherText(base::span(empty).first<1>(), &plain));
  EXPECT_TRUE(engine.HasPartialResponse());
  auto middle = std::vector<uint8_t>(empty.begin() + 1, empty.end());
  middle.insert(middle.end(), full_frame.begin(), full_frame.begin() + 3);
  ASSERT_TRUE(engine.FeedCipherText(middle, &plain));
  EXPECT_TRUE(plain.empty());

  auto rest = std::vector<uint8_t>(full_frame.begin() + 3, full_frame.end());
  rest.insert(rest.end(), tail.begin(), tail.end());
  ASSERT_TRUE(engine.FeedCipherText(rest, &plain));
  EXPECT_FALSE(engine.HasPartialResponse());
  ASSERT_EQ(plain.size(), full.size() + sizeof(kTail));
  EXPECT_TRUE(std::ranges::equal(base::span(plain).first(full.size()), full));
  EXPECT_TRUE(
      std::ranges::equal(base::span(plain).last<sizeof(kTail)>(), kTail));

  auto tampered = MakeFrame(reference.get(), 3, kMasks[3], kTail);
  tampered[2] ^= 1;
  EXPECT_FALSE(engine.FeedCipherText(tampered, &plain));
  EXPECT_EQ(plain.size(), full.size() + sizeof(kTail));
  EXPECT_FALSE(engine.FeedCipherText({}, &plain));
}

TEST_P(LeafVmessStreamEngineTest, RejectsNonceReuseInBothDirections) {
  LeafVmessStreamEngine writer(MakeMaterial(GetParam()));
  LeafVmessStreamEngine reader(MakeMaterial(GetParam()));
  bssl::ScopedEVP_AEAD_CTX reference;
  InitBodyCipher(reference.get(), GetParam());

  constexpr uint8_t kData[] = {0x5a};
  std::vector<uint8_t> wire;
  std::vector<uint8_t> plain;
  ASSERT_TRUE(reader.FeedCipherText(MakeResponseHeader(), &plain));
  for (uint32_t i = 0; i < kMaxChunkCount; ++i) {
    writer.QueuePlainText(kData);
    ASSERT_TRUE(writer.ProduceCipherText(&wire)) << i;
    ASSERT_TRUE(reader.FeedCipherText(wire, &plain)) << i;
  }
  CheckFrame(reference.get(), 0xffff, kLastMask, kData, wire);
  EXPECT_EQ(plain, std::vector<uint8_t>(kMaxChunkCount, kData[0]));
  EXPECT_TRUE(reader.FeedCipherText({}, &plain));
  EXPECT_TRUE(writer.ProduceCipherText(&wire));
  EXPECT_TRUE(wire.empty());

  writer.QueuePlainText(kData);
  EXPECT_FALSE(writer.ProduceCipherText(&wire));
  EXPECT_TRUE(wire.empty());
  EXPECT_FALSE(writer.ProduceCipherText(&wire));

  const auto reused = MakeFrame(reference.get(), 0, kExhaustedMask, kData);
  EXPECT_FALSE(reader.FeedCipherText(reused, &plain));
  EXPECT_EQ(plain.size(), kMaxChunkCount);
  EXPECT_FALSE(reader.FeedCipherText({}, &plain));
}

INSTANTIATE_TEST_SUITE_P(
    Ciphers,
    LeafVmessStreamEngineTest,
    testing::Values(VmessSecurityCipher::kAes128Gcm,
                    VmessSecurityCipher::kChacha20Poly1305));

}  // namespace
}  // namespace net::chromium_leaf
