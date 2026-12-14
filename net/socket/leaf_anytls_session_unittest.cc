// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "net/socket/leaf_anytls_session.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/location.h"
#include "base/numerics/byte_conversions.h"
#include "base/run_loop.h"
#include "base/strings/string_view_util.h"
#include "base/task/sequenced_task_runner.h"
#include "crypto/hash.h"
#include "net/base/address_list.h"
#include "net/base/host_port_pair.h"
#include "net/base/io_buffer.h"
#include "net/base/ip_address.h"
#include "net/base/net_errors.h"
#include "net/base/test_completion_callback.h"
#include "net/socket/socket_test_util.h"
#include "net/test/test_with_task_environment.h"
#include "net/traffic_annotation/network_traffic_annotation_test_helper.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace net {
namespace {

constexpr std::string_view kTestPassword = "test-only";
constexpr size_t kAuthSize = 64;

class RecordingSocket : public MockTCPClientSocket {
 public:
  RecordingSocket(SocketDataProvider* provider, IoMode mode)
      : MockTCPClientSocket(
            AddressList::CreateFromIPAddress(IPAddress::IPv4Localhost(), 443),
            nullptr,
            provider),
        mode_(mode) {
    provider->set_connect_data(MockConnect(SYNCHRONOUS, OK));
  }

  int Write(IOBuffer* buffer,
            int length,
            CompletionOnceCallback callback,
            const NetworkTrafficAnnotationTag& annotation) override {
    const int written = std::min(length, length >= 4096 ? 4096 : 19);
    const auto bytes = buffer->first(written);
    output_.insert(output_.end(), bytes.begin(), bytes.end());
    if (auto error = std::exchange(next_paused_write_error_, std::nullopt)) {
      paused_write_ =
          base::BindOnce(std::move(callback), *error == OK ? written : *error);
      return ERR_IO_PENDING;
    }
    if (mode_ == SYNCHRONOUS) {
      return written;
    }
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(std::move(callback), written));
    return ERR_IO_PENDING;
  }

  base::span<const uint8_t> output() const { return output_; }

  void PauseNextWrite(int error = OK) { next_paused_write_error_ = error; }
  void ResumeWrite() { std::move(paused_write_).Run(); }

 private:
  const IoMode mode_;
  std::vector<uint8_t> output_;
  std::optional<int> next_paused_write_error_;
  base::OnceClosure paused_write_;
};

void AppendFrame(std::vector<uint8_t>& wire,
                 uint8_t command,
                 uint32_t stream,
                 std::string_view data = {}) {
  wire.push_back(command);
  const auto id = base::U32ToBigEndian(stream);
  const auto length = base::U16ToBigEndian(data.size());
  wire.insert(wire.end(), id.begin(), id.end());
  wire.insert(wire.end(), length.begin(), length.end());
  wire.insert(wire.end(), data.begin(), data.end());
}

struct Frame {
  uint8_t command;
  uint32_t stream;
  std::string payload;
};

std::vector<Frame> ReadFrames(base::span<const uint8_t> wire) {
  std::vector<Frame> frames;
  while (wire.size() >= 7) {
    const size_t size = base::U16FromBigEndian(wire.subspan<5, 2>());
    if (wire.size() < 7 + size) {
      break;
    }
    if (wire[0] != 0) {
      frames.push_back(
          {wire[0], base::U32FromBigEndian(wire.subspan<1, 4>()),
           std::string(base::as_string_view(wire.subspan(7u, size)))});
    }
    wire = wire.subspan(7 + size);
  }
  EXPECT_TRUE(wire.empty());
  return frames;
}

class LeafAnyTlsSessionTest : public testing::TestWithParam<IoMode>,
                              public WithTaskEnvironment {};

TEST_P(LeafAnyTlsSessionTest, HandshakePaddingHeartbeatAndStreamEnd) {
  std::vector<uint8_t> server;
  AppendFrame(server, 10, 0, "v=2");
  AppendFrame(server, 7, 1);
  AppendFrame(server, 0, 0, "padding");
  AppendFrame(server, 2, 1, "abc");
  AppendFrame(server, 8, 7);
  AppendFrame(server, 2, 1, "def");
  AppendFrame(server, 3, 1);
  const auto bytes = base::span(server);
  const MockRead reads[] = {
      MockRead(GetParam(), bytes.first(3u)),
      MockRead(GetParam(), bytes.subspan(3u, 32u)),
      MockRead(GetParam(), bytes.subspan(35u)),
  };
  StaticSocketDataProvider provider(reads, {});
  RecordingSocket transport(&provider, GetParam());
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport.Connect(callback.callback()));
  LeafAnyTlsSession session(transport, TRAFFIC_ANNOTATION_FOR_TESTS);
  ASSERT_EQ(OK, callback.GetResult(session.Connect(
                    kTestPassword, HostPortPair("example.test", 443),
                    callback.callback())));
  ASSERT_GE(transport.output().size(), kAuthSize);
  EXPECT_TRUE(std::ranges::equal(transport.output().first(32u),
                                 crypto::hash::Sha256(kTestPassword)));
  EXPECT_EQ(30, base::U16FromBigEndian(transport.output().subspan<32, 2>()));
  const auto startup = ReadFrames(transport.output().subspan(kAuthSize));
  ASSERT_EQ(3u, startup.size());
  EXPECT_EQ(4, startup[0].command);
  EXPECT_TRUE(startup[0].payload.starts_with("v=2\n"));
  EXPECT_EQ(1, startup[1].command);
  EXPECT_EQ(1u, startup[1].stream);
  EXPECT_EQ(2, startup[2].command);
  constexpr char address[] =
      "\x03\x0c"
      "example.test"
      "\x01\xbb";
  EXPECT_EQ(std::string_view(address, sizeof(address) - 1), startup[2].payload);

  auto buffer = base::MakeRefCounted<IOBufferWithSize>(3);
  EXPECT_EQ(2, callback.GetResult(
                   session.Read(buffer.get(), 2, callback.callback())));
  EXPECT_EQ("ab", base::as_string_view(buffer->first(2u)));
  EXPECT_EQ(1, callback.GetResult(
                   session.Read(buffer.get(), 3, callback.callback())));
  EXPECT_EQ("c", base::as_string_view(buffer->first(1u)));
  EXPECT_EQ(3, callback.GetResult(
                   session.Read(buffer.get(), 3, callback.callback())));
  EXPECT_EQ("def", base::as_string_view(buffer->first(3u)));
  EXPECT_EQ(0, callback.GetResult(
                   session.Read(buffer.get(), 3, callback.callback())));
  EXPECT_FALSE(session.IsOpen());
  base::RunLoop().RunUntilIdle();
  const auto frames = ReadFrames(transport.output().subspan(kAuthSize));
  ASSERT_EQ(4u, frames.size());
  EXPECT_EQ(9, frames.back().command);
  EXPECT_EQ(7u, frames.back().stream);
  EXPECT_TRUE(frames.back().payload.empty());
}

TEST_P(LeafAnyTlsSessionTest,
       WritesRespectFrameLengthAndTransportPartialWrites) {
  std::vector<uint8_t> server;
  AppendFrame(server, 6, 0, "stop=0");
  AppendFrame(server, 7, 1);
  const MockRead reads[] = {MockRead(GetParam(), base::span(server))};
  StaticSocketDataProvider provider(reads, {});
  RecordingSocket transport(&provider, GetParam());
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport.Connect(callback.callback()));
  LeafAnyTlsSession session(transport, TRAFFIC_ANNOTATION_FOR_TESTS);
  ASSERT_EQ(OK, callback.GetResult(session.Connect(
                    kTestPassword, HostPortPair("127.0.0.1", 80),
                    callback.callback())));
  auto buffer = base::MakeRefCounted<StringIOBuffer>(std::string(65536, 'x'));
  EXPECT_EQ(65535, callback.GetResult(session.Write(
                       buffer.get(), buffer->size(), callback.callback(),
                       TRAFFIC_ANNOTATION_FOR_TESTS)));
  auto next = base::MakeRefCounted<StringIOBuffer>("next");
  EXPECT_EQ(4, callback.GetResult(session.Write(
                   next.get(), next->size(), callback.callback(),
                   TRAFFIC_ANNOTATION_FOR_TESTS)));
  const auto frames = ReadFrames(transport.output().subspan(kAuthSize));
  ASSERT_EQ(5u, frames.size());
  EXPECT_EQ(2, frames[3].command);
  EXPECT_EQ(1u, frames[3].stream);
  EXPECT_EQ(std::string(65535, 'x'), frames[3].payload);
  EXPECT_EQ(2, frames[4].command);
  EXPECT_EQ(1u, frames[4].stream);
  EXPECT_EQ("next", frames[4].payload);
}

TEST_P(LeafAnyTlsSessionTest, ReadsFragmentedMaximumFrameAndFollowingFrames) {
  constexpr size_t kReadChunk = 16 * 1024;
  constexpr size_t kMaxPayload = 65535;
  std::vector<uint8_t> server;
  AppendFrame(server, 7, 1);
  const std::string payload = std::string(kReadChunk, 'a') +
                              std::string(kMaxPayload - kReadChunk, 'b');
  AppendFrame(server, 2, 1, payload);
  AppendFrame(server, 2, 1, "next");
  AppendFrame(server, 3, 1);
  const auto bytes = base::span(server);
  const MockRead reads[] = {
      MockRead(GetParam(), bytes.first(kReadChunk)),
      MockRead(GetParam(), bytes.subspan(kReadChunk, kReadChunk)),
      MockRead(GetParam(), bytes.subspan(kReadChunk * 2, kReadChunk)),
      MockRead(GetParam(), bytes.subspan(kReadChunk * 3, kReadChunk)),
      MockRead(GetParam(), bytes.subspan(kReadChunk * 4)),
  };
  StaticSocketDataProvider provider(reads, {});
  RecordingSocket transport(&provider, GetParam());
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport.Connect(callback.callback()));
  LeafAnyTlsSession session(transport, TRAFFIC_ANNOTATION_FOR_TESTS);
  ASSERT_EQ(OK, callback.GetResult(session.Connect(
                    kTestPassword, HostPortPair("127.0.0.1", 80),
                    callback.callback())));
  EXPECT_FALSE(session.IsIdle());
  auto buffer = base::MakeRefCounted<IOBufferWithSize>(kMaxPayload);
  ASSERT_EQ(11, callback.GetResult(session.Read(buffer.get(), 11,
                                               callback.callback())));
  EXPECT_EQ(std::string_view(payload).substr(0, 11),
            base::as_string_view(buffer->first(11u)));
  EXPECT_FALSE(session.IsIdle());
  ASSERT_EQ(static_cast<int>(kMaxPayload - 11),
            callback.GetResult(session.Read(buffer.get(), buffer->size(),
                                            callback.callback())));
  EXPECT_EQ(std::string_view(payload).substr(11),
            base::as_string_view(buffer->first(kMaxPayload - 11)));
  ASSERT_EQ(4, callback.GetResult(session.Read(buffer.get(), buffer->size(),
                                              callback.callback())));
  EXPECT_EQ("next", base::as_string_view(buffer->first(4u)));
  EXPECT_EQ(0, callback.GetResult(session.Read(buffer.get(), buffer->size(),
                                              callback.callback())));
  EXPECT_FALSE(session.IsOpen());
}

TEST_P(LeafAnyTlsSessionTest, FailedStreamOpen) {
  std::vector<uint8_t> server;
  AppendFrame(server, 7, 1, "dial failed");
  const MockRead reads[] = {MockRead(GetParam(), base::span(server))};
  StaticSocketDataProvider provider(reads, {});
  RecordingSocket transport(&provider, GetParam());
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport.Connect(callback.callback()));
  LeafAnyTlsSession session(transport, TRAFFIC_ANNOTATION_FOR_TESTS);
  EXPECT_EQ(ERR_TUNNEL_CONNECTION_FAILED,
            callback.GetResult(session.Connect(
                kTestPassword, HostPortPair("example.test", 443),
                callback.callback())));
  EXPECT_FALSE(session.IsOpen());
}

TEST_P(LeafAnyTlsSessionTest, WaitsForHeartbeatWriteBeforeReadingMoreFrames) {
  std::vector<uint8_t> server;
  AppendFrame(server, 6, 0, "stop=0");
  AppendFrame(server, 7, 1);
  AppendFrame(server, 8, 10);
  AppendFrame(server, 8, 11);
  AppendFrame(server, 2, 1, "data");
  const MockRead reads[] = {MockRead(GetParam(), base::span(server))};
  StaticSocketDataProvider provider(reads, {});
  RecordingSocket transport(&provider, GetParam());
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport.Connect(callback.callback()));
  LeafAnyTlsSession session(transport, TRAFFIC_ANNOTATION_FOR_TESTS);
  ASSERT_EQ(OK, callback.GetResult(session.Connect(
                    kTestPassword, HostPortPair("127.0.0.1", 80),
                    callback.callback())));

  const size_t startup_size = transport.output().size();
  transport.PauseNextWrite();
  auto buffer = base::MakeRefCounted<IOBufferWithSize>(4);
  EXPECT_EQ(ERR_IO_PENDING, session.Read(buffer.get(), 4, callback.callback()));
  base::RunLoop().RunUntilIdle();
  EXPECT_FALSE(callback.have_result());
  const auto first_reply = ReadFrames(transport.output().subspan(startup_size));
  ASSERT_EQ(1u, first_reply.size());
  EXPECT_EQ(9, first_reply[0].command);
  EXPECT_EQ(10u, first_reply[0].stream);

  transport.ResumeWrite();
  EXPECT_EQ(4, callback.WaitForResult());
  EXPECT_EQ("data", base::as_string_view(buffer->span()));
  const auto both_replies =
      ReadFrames(transport.output().subspan(startup_size));
  ASSERT_EQ(2u, both_replies.size());
  EXPECT_EQ(9, both_replies[1].command);
  EXPECT_EQ(11u, both_replies[1].stream);
}

TEST_P(LeafAnyTlsSessionTest, ReadAfterFailedHeartbeatWriteReturnsError) {
  std::vector<uint8_t> server;
  AppendFrame(server, 7, 1);
  AppendFrame(server, 8, 10);
  const MockRead reads[] = {MockRead(GetParam(), base::span(server))};
  StaticSocketDataProvider provider(reads, {});
  RecordingSocket transport(&provider, GetParam());
  TestCompletionCallback callback;
  ASSERT_EQ(OK, transport.Connect(callback.callback()));
  LeafAnyTlsSession session(transport, TRAFFIC_ANNOTATION_FOR_TESTS);
  ASSERT_EQ(OK, callback.GetResult(session.Connect(
                    kTestPassword, HostPortPair("127.0.0.1", 80),
                    callback.callback())));

  transport.PauseNextWrite(ERR_CONNECTION_RESET);
  auto buffer = base::MakeRefCounted<IOBufferWithSize>(4);
  ASSERT_EQ(ERR_IO_PENDING,
            session.Read(buffer.get(), buffer->size(), callback.callback()));
  transport.ResumeWrite();
  EXPECT_EQ(ERR_CONNECTION_RESET, callback.WaitForResult());
  EXPECT_FALSE(session.IsOpen());
  EXPECT_EQ(ERR_CONNECTION_RESET,
            session.Read(buffer.get(), buffer->size(), callback.callback()));
}

INSTANTIATE_TEST_SUITE_P(AllIoModes,
                         LeafAnyTlsSessionTest,
                         testing::Values(SYNCHRONOUS, ASYNC));

}  // namespace
}  // namespace net
