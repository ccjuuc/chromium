// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// VMess AEAD client request + chunked stream (aligned with Leaf
// leaf/src/proxy/vmess). C++ implementation using BoringSSL / zlib CRC32.

#ifndef NET_SOCKET_LEAF_VMESS_ENGINE_H_
#define NET_SOCKET_LEAF_VMESS_ENGINE_H_

#include <stdint.h>

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "base/containers/span.h"
#include "net/base/net_export.h"

namespace net::chromium_leaf {

enum class VmessSecurityCipher : uint8_t {
  kAes128Gcm = 0x03,
  kChacha20Poly1305 = 0x04,
};

struct VmessSessionMaterial {
  std::array<uint8_t, 16> request_body_key{};
  std::array<uint8_t, 16> request_body_iv{};
  std::array<uint8_t, 16> response_body_key{};
  std::array<uint8_t, 16> response_body_iv{};
  uint8_t response_header = 0;
  VmessSecurityCipher security = VmessSecurityCipher::kChacha20Poly1305;
};

// Builds VMess AEAD request bytes (first wire payload). `security` selects body
// cipher (default Leaf outbound: chacha20-poly1305). Returns false on failure.
bool LeafVmessBuildClientRequest(
    const std::array<uint8_t, 16>& uuid,
    std::string_view dest_host,
    uint16_t dest_port,
    std::string_view security_cipher_name,
    std::vector<uint8_t>* handshake_out,
    VmessSessionMaterial* session_out);

class NET_EXPORT_PRIVATE LeafVmessStreamEngine {
 public:
  explicit LeafVmessStreamEngine(VmessSessionMaterial session);
  LeafVmessStreamEngine(const LeafVmessStreamEngine&) = delete;
  LeafVmessStreamEngine& operator=(const LeafVmessStreamEngine&) = delete;
  ~LeafVmessStreamEngine();

  // Feeds post-handshake ciphertext from the transport. Appends any decrypted
  // plaintext to |out_plain|.
  bool FeedCipherText(base::span<const uint8_t> data,
                      std::vector<uint8_t>* out_plain);

  void QueuePlainText(base::span<const uint8_t> data);
  bool ProduceCipherText(std::vector<uint8_t>* out_cipher);
  bool HasPartialResponse() const {
    return rx_offset_ != rx_queue_.size() || chunk_length_ ||
           (response_header_length_ && !response_header_done_);
  }
  bool response_header_done() const { return response_header_done_; }

 private:
  struct BodyCipher;

  bool DecryptResponseHeader();

  VmessSessionMaterial session_;
  std::unique_ptr<BodyCipher> encoder_;
  std::unique_ptr<BodyCipher> decoder_;

  std::vector<uint8_t> rx_queue_;
  size_t rx_offset_ = 0;
  std::optional<size_t> chunk_length_;
  size_t chunk_padding_ = 0;
  std::optional<size_t> response_header_length_;
  bool response_header_done_ = false;
  bool read_failed_ = false;

  std::vector<uint8_t> tx_plain_;
  size_t tx_offset_ = 0;
  bool write_failed_ = false;

  static constexpr size_t kTagLen = 16;
  static constexpr size_t kMaxPayload = 0x4000;
};

}  // namespace net::chromium_leaf

#endif  // NET_SOCKET_LEAF_VMESS_ENGINE_H_
