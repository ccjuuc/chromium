// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "net/socket/leaf_client_socket.h"

#include "net/net_buildflags.h"

#if BUILDFLAG(ENABLE_CHROMIUM_LEAF) && BUILDFLAG(ENABLE_WEBSOCKETS)

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "base/functional/bind.h"
#include "base/location.h"
#include "base/strings/string_view_util.h"
#include "base/task/sequenced_task_runner.h"
#include "net/base/address_list.h"
#include "net/base/host_port_pair.h"
#include "net/base/io_buffer.h"
#include "net/base/ip_address.h"
#include "net/base/net_errors.h"
#include "net/base/test_completion_callback.h"
#include "net/socket/chromium_leaf_vless_handshake.h"
#include "net/socket/socket_test_util.h"
#include "net/test/test_with_task_environment.h"
#include "net/traffic_annotation/network_traffic_annotation_test_helper.h"
#include "net/websockets/websocket_handshake_challenge.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace net {
namespace {

constexpr char kTestUuid[] = "c011f954-c67a-4f83-a077-877833525f48";
constexpr char kTestPassword[] = "test-only";
constexpr char kHttpHeaderEnd[] = "\r\n\r\n";

class LeafMockTransport : public MockTCPClientSocket {
 public:
  LeafMockTransport(SocketDataProvider* provider, IoMode mode)
      : MockTCPClientSocket(
            AddressList::CreateFromIPAddress(IPAddress::IPv4Localhost(), 443),
            nullptr,
            provider),
        mode_(mode) {
    provider->set_connect_data(MockConnect(SYNCHRONOUS, OK));
  }

  void SetWebSocketFrames(std::string frames, size_t coalesced_bytes = 0) {
    websocket_frames_ = std::move(frames);
    coalesced_bytes_ = coalesced_bytes;
  }

  void SetTcpReply(std::string bytes, size_t first_chunk_size) {
    reply_data_ = std::move(bytes);
    first_reply_chunk_size_ = first_chunk_size;
  }

  void RejectWebSocketAccept() { invalid_websocket_accept_ = true; }
  void FailWrites() { fail_writes_ = true; }

  std::string_view written() const { return written_; }

  int Write(IOBuffer* buffer,
            int length,
            CompletionOnceCallback callback,
            const NetworkTrafficAnnotationTag& annotation) override {
    if (fail_writes_) {
      return Complete(std::move(callback), ERR_CONNECTION_RESET);
    }
    const int count = std::min(length, length >= 2048 ? 1024 : 17);
    written_.append(base::as_string_view(buffer->first(count)));
    return Complete(std::move(callback), count);
  }

  int Read(IOBuffer* buffer,
           int length,
           CompletionOnceCallback callback) override {
    if (reply_data_.empty() && !PrepareReply()) {
      return ERR_INVALID_RESPONSE;
    }
    const size_t max_chunk = reply_offset_ == 0 ? first_reply_chunk_size_ : 2;
    const auto bytes = std::string_view(reply_data_)
                           .substr(reply_offset_)
                           .substr(0, std::min<size_t>(length, max_chunk));
    buffer->first(bytes.size()).copy_from(base::as_byte_span(bytes));
    reply_offset_ += bytes.size();
    return Complete(std::move(callback), static_cast<int>(bytes.size()));
  }

 private:
  int Complete(CompletionOnceCallback callback, int result) {
    if (mode_ == SYNCHRONOUS) {
      return result;
    }
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(std::move(callback), result));
    return ERR_IO_PENDING;
  }

  bool PrepareReply() {
    constexpr std::string_view kKeyHeader = "\r\nSec-WebSocket-Key: ";
    const size_t key_header_pos = written_.find(kKeyHeader);
    if (key_header_pos == std::string::npos) {
      return false;
    }
    const size_t key_start = key_header_pos + kKeyHeader.size();
    const size_t key_end = written_.find("\r\n", key_start);
    if (key_end == std::string::npos) {
      return false;
    }
    const std::string accept =
        invalid_websocket_accept_
            ? "invalid-accept"
            : ComputeSecWebSocketAccept(std::string_view(written_).substr(
                  key_start, key_end - key_start));
    reply_data_ =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " +
        accept + kHttpHeaderEnd;
    first_reply_chunk_size_ = reply_data_.size() + coalesced_bytes_;
    reply_data_.append(websocket_frames_);
    return true;
  }

  const IoMode mode_;
  bool invalid_websocket_accept_ = false;
  bool fail_writes_ = false;
  std::string written_;
  std::string websocket_frames_;
  std::string reply_data_;
  size_t coalesced_bytes_ = 0;
  size_t first_reply_chunk_size_ = 0;
  size_t reply_offset_ = 0;
};

class LeafClientSocketTest : public testing::TestWithParam<IoMode>,
                             public WithTaskEnvironment {};

void ExpectReadAndEof(LeafClientSocket& socket, std::string_view expected) {
  auto buffer = base::MakeRefCounted<IOBufferWithSize>(5);
  TestCompletionCallback callback;
  std::string received;
  while (received.size() < expected.size()) {
    const int result = callback.GetResult(
        socket.Read(buffer.get(), buffer->size(), callback.callback()));
    ASSERT_GT(result, 0);
    received.append(base::as_string_view(buffer->first(result)));
  }
  EXPECT_EQ(expected, received);
  EXPECT_EQ(0, callback.GetResult(socket.Read(buffer.get(), buffer->size(),
                                              callback.callback())));
}

void ExpectSocketFailure(LeafClientSocket& socket) {
  EXPECT_FALSE(socket.IsConnected());
  auto buffer = base::MakeRefCounted<IOBufferWithSize>(1);
  buffer->span()[0] = 'x';
  TestCompletionCallback callback;
  const int read_result =
      socket.Read(buffer.get(), buffer->size(), callback.callback());
  ASSERT_NE(ERR_IO_PENDING, read_result);
  EXPECT_LT(read_result, 0);
  const int write_result =
      socket.Write(buffer.get(), buffer->size(), callback.callback(),
                   TRAFFIC_ANNOTATION_FOR_TESTS);
  EXPECT_NE(ERR_IO_PENDING, write_result);
  EXPECT_LT(write_result, 0);
}

TEST_P(LeafClientSocketTest, VmessFlushesEveryFrameAcrossPartialWrites) {
  StaticSocketDataProvider provider;
  auto transport = std::make_unique<LeafMockTransport>(&provider, GetParam());
  auto* wire = transport.get();
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport->Connect(callback.callback()));
  LeafClientSocket socket(std::move(transport),
                          HostPortPair("example.test", 443),
                          LeafOutboundProtocol::kVmess, kTestUuid, "type=tcp",
                          "", "proxy.test", TRAFFIC_ANNOTATION_FOR_TESTS);
  ASSERT_EQ(OK, callback.GetResult(socket.Connect(callback.callback())));

  const size_t request_size = wire->written().size();
  constexpr int kPayloadSize = 64 * 1024;
  auto data =
      base::MakeRefCounted<StringIOBuffer>(std::string(kPayloadSize, 'x'));
  EXPECT_EQ(kPayloadSize, callback.GetResult(socket.Write(
                              data.get(), data->size(), callback.callback(),
                              TRAFFIC_ANNOTATION_FOR_TESTS)));

  // A 64 KiB write takes five VMess records. Each carries a two-byte length,
  // a 16-byte tag, and at most 63 bytes of random padding.
  constexpr size_t kFrameCount = 5;
  constexpr size_t kFrameOverhead = 2 + 16;
  constexpr size_t kMaxPadding = 63;
  const size_t body_size = wire->written().size() - request_size;
  EXPECT_GE(body_size, kPayloadSize + kFrameCount * kFrameOverhead);
  EXPECT_LE(body_size,
            kPayloadSize + kFrameCount * (kFrameOverhead + kMaxPadding));
}

TEST_P(LeafClientSocketTest, WebSocketWritesAndSplitVlessResponse) {
  for (auto protocol :
       {LeafOutboundProtocol::kVless, LeafOutboundProtocol::kTrojan}) {
    SCOPED_TRACE(static_cast<int>(protocol));
    StaticSocketDataProvider provider;
    auto transport = std::make_unique<LeafMockTransport>(&provider, GetParam());
    auto* wire = transport.get();
    TestCompletionCallback callback;
    ASSERT_EQ(OK, transport->Connect(callback.callback()));
    const bool vless = protocol == LeafOutboundProtocol::kVless;
    if (vless) {
      // Split the VLESS version, addon length, and addon across WS messages.
      // Coalesce the first byte of the first frame with the upgrade response.
      transport->SetWebSocketFrames(std::string("\x82\x01\x00"
                                                "\x82\x02\x02x"
                                                "\x82\x06yreply",
                                                15),
                                    1);
    }
    LeafClientSocket socket(
        std::move(transport), HostPortPair("example.test", 443), protocol,
        vless ? kTestUuid : kTestPassword, "type=ws&path=%2Ftest", "",
        "proxy.test", TRAFFIC_ANNOTATION_FOR_TESTS);
    ASSERT_EQ(OK, callback.GetResult(socket.Connect(callback.callback())));

    auto data =
        base::MakeRefCounted<StringIOBuffer>("partial WebSocket writes");
    const size_t handshake_size = wire->written().size();
    EXPECT_EQ(data->size(), callback.GetResult(socket.Write(
                                data.get(), data->size(), callback.callback(),
                                TRAFFIC_ANNOTATION_FOR_TESTS)));
    const auto frame =
        base::as_byte_span(wire->written().substr(handshake_size));
    constexpr size_t kMaskedHeaderSize = 6;
    ASSERT_EQ(kMaskedHeaderSize + data->span().size(), frame.size());
    EXPECT_EQ(0x82, frame[0]);
    EXPECT_EQ(0x80 | data->size(), frame[1]);
    const auto mask = frame.subspan<2, 4>();
    auto payload = frame.subspan(kMaskedHeaderSize);
    for (size_t i = 0; i < payload.size(); ++i) {
      EXPECT_EQ(data->span()[i], payload[i] ^ mask[i % mask.size()]);
    }

    if (vless) {
      ExpectReadAndEof(socket, "reply");
    }
  }
}

TEST_P(LeafClientSocketTest, RejectsInvalidWebSocketAccept) {
  StaticSocketDataProvider provider;
  auto transport = std::make_unique<LeafMockTransport>(&provider, GetParam());
  transport->RejectWebSocketAccept();
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport->Connect(callback.callback()));
  LeafClientSocket socket(std::move(transport),
                          HostPortPair("example.test", 443),
                          LeafOutboundProtocol::kVless, kTestUuid, "type=ws",
                          "", "proxy.test", TRAFFIC_ANNOTATION_FOR_TESTS);

  EXPECT_NE(OK, callback.GetResult(socket.Connect(callback.callback())));
  EXPECT_FALSE(socket.IsConnected());
}

TEST_P(LeafClientSocketTest, WebSocketDeliversPrefixOfLargeBinaryFrame) {
  StaticSocketDataProvider provider;
  auto transport = std::make_unique<LeafMockTransport>(&provider, GetParam());
  // This frame declares 16 MiB + 1 bytes. The mock only sends three bytes.
  constexpr char kFramePrefix[] =
      "\x82\x7f\x00\x00\x00\x00\x01\x00\x00\x01"
      "abc";
  transport->SetWebSocketFrames(
      std::string(kFramePrefix, sizeof(kFramePrefix) - 1),
      sizeof(kFramePrefix) - 1);
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport->Connect(callback.callback()));
  LeafClientSocket socket(
      std::move(transport), HostPortPair("example.test", 443),
      LeafOutboundProtocol::kTrojan, kTestPassword, "type=ws", "", "proxy.test",
      TRAFFIC_ANNOTATION_FOR_TESTS);
  ASSERT_EQ(OK, callback.GetResult(socket.Connect(callback.callback())));

  auto buffer = base::MakeRefCounted<IOBufferWithSize>(3);
  ASSERT_EQ(3, callback.GetResult(socket.Read(buffer.get(), buffer->size(),
                                              callback.callback())));
  EXPECT_EQ("abc", base::as_string_view(buffer->span()));
}

TEST_P(LeafClientSocketTest, WebSocketContinuationWithInterleavedControlFrame) {
  StaticSocketDataProvider provider;
  auto transport = std::make_unique<LeafMockTransport>(&provider, GetParam());
  constexpr char kFrames[] =
      "\x02\x02"
      "ab"
      "\x89\x01?"
      "\x80\x02"
      "cd"
      "\x88\x00";
  transport->SetWebSocketFrames(std::string(kFrames, sizeof(kFrames) - 1));
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport->Connect(callback.callback()));
  LeafClientSocket socket(
      std::move(transport), HostPortPair("example.test", 443),
      LeafOutboundProtocol::kTrojan, kTestPassword, "type=ws", "", "proxy.test",
      TRAFFIC_ANNOTATION_FOR_TESTS);
  ASSERT_EQ(OK, callback.GetResult(socket.Connect(callback.callback())));

  ExpectReadAndEof(socket, "abcd");
}

TEST_P(LeafClientSocketTest, VlessTcpStripsSplitResponseHeaderWithAddon) {
  StaticSocketDataProvider provider;
  auto transport = std::make_unique<LeafMockTransport>(&provider, GetParam());
  constexpr char kResponse[] = "\x00\x02xyreply";
  transport->SetTcpReply(std::string(kResponse, sizeof(kResponse) - 1), 1);
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport->Connect(callback.callback()));
  LeafClientSocket socket(std::move(transport),
                          HostPortPair("example.test", 443),
                          LeafOutboundProtocol::kVless, kTestUuid, "type=tcp",
                          "", "proxy.test", TRAFFIC_ANNOTATION_FOR_TESTS);
  ASSERT_EQ(OK, callback.GetResult(socket.Connect(callback.callback())));

  ExpectReadAndEof(socket, "reply");
}

TEST_P(LeafClientSocketTest, VisionTcpPreservesRawDataAtDirectCopyTransition) {
  StaticSocketDataProvider provider;
  auto transport = std::make_unique<LeafMockTransport>(&provider, GetParam());
  std::array<uint8_t, 16> uuid;
  ASSERT_TRUE(LeafVlessParseUuid(kTestUuid, &uuid));
  // VLESS response header, Vision UUID, PaddingDirect (2), then the two-byte
  // lengths of the three-byte content and zero-byte padding.
  std::string response("\x00\x00", 2);
  response.append(base::as_string_view(base::span(uuid)));
  response.append("\x02\x00\x03\x00\x00", 5);
  response.append("abcraw");
  // The direct-mode "raw" bytes arrive in the same transport read as the
  // Vision block. "next" arrives in a later transport read.
  const size_t first_chunk_size = response.size();
  response.append("next");
  transport->SetTcpReply(std::move(response), first_chunk_size);
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport->Connect(callback.callback()));
  LeafClientSocket socket(
      std::move(transport), HostPortPair("example.test", 443),
      LeafOutboundProtocol::kVless, kTestUuid, "type=tcp&flow=xtls-rprx-vision",
      "", "proxy.test", TRAFFIC_ANNOTATION_FOR_TESTS);
  ASSERT_EQ(OK, callback.GetResult(socket.Connect(callback.callback())));

  ExpectReadAndEof(socket, "abcrawnext");
}

TEST_P(LeafClientSocketTest, WebSocketWriteFailureClosesSocket) {
  StaticSocketDataProvider provider;
  auto transport = std::make_unique<LeafMockTransport>(&provider, GetParam());
  auto* wire = transport.get();
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport->Connect(callback.callback()));
  LeafClientSocket socket(
      std::move(transport), HostPortPair("example.test", 443),
      LeafOutboundProtocol::kTrojan, kTestPassword, "type=ws", "", "proxy.test",
      TRAFFIC_ANNOTATION_FOR_TESTS);
  ASSERT_EQ(OK, callback.GetResult(socket.Connect(callback.callback())));
  ASSERT_TRUE(socket.IsConnected());
  wire->FailWrites();

  auto buffer = base::MakeRefCounted<StringIOBuffer>("payload");
  EXPECT_EQ(ERR_CONNECTION_RESET,
            callback.GetResult(socket.Write(buffer.get(), buffer->size(),
                                            callback.callback(),
                                            TRAFFIC_ANNOTATION_FOR_TESTS)));
  ExpectSocketFailure(socket);
}

TEST_P(LeafClientSocketTest, InvalidWebSocketFrameClosesSocket) {
  StaticSocketDataProvider provider;
  auto transport = std::make_unique<LeafMockTransport>(&provider, GetParam());
  // RSV1 cannot be set without a negotiated extension.
  transport->SetWebSocketFrames(std::string("\xc2\x00", 2));
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport->Connect(callback.callback()));
  LeafClientSocket socket(
      std::move(transport), HostPortPair("example.test", 443),
      LeafOutboundProtocol::kTrojan, kTestPassword, "type=ws", "", "proxy.test",
      TRAFFIC_ANNOTATION_FOR_TESTS);
  ASSERT_EQ(OK, callback.GetResult(socket.Connect(callback.callback())));
  ASSERT_TRUE(socket.IsConnected());

  auto buffer = base::MakeRefCounted<IOBufferWithSize>(5);
  EXPECT_EQ(ERR_INVALID_RESPONSE,
            callback.GetResult(socket.Read(buffer.get(), buffer->size(),
                                           callback.callback())));
  ExpectSocketFailure(socket);
}

INSTANTIATE_TEST_SUITE_P(AllIoModes,
                         LeafClientSocketTest,
                         testing::Values(SYNCHRONOUS, ASYNC));

}  // namespace
}  // namespace net

#endif  // BUILDFLAG(ENABLE_CHROMIUM_LEAF) && BUILDFLAG(ENABLE_WEBSOCKETS)
