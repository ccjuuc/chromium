// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "net/socket/leaf_anytls_session.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "base/check.h"
#include "base/check_op.h"
#include "base/functional/bind.h"
#include "base/location.h"
#include "base/numerics/byte_conversions.h"
#include "base/rand_util.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_view_util.h"
#include "base/task/sequenced_task_runner.h"
#include "crypto/hash.h"
#include "net/base/host_port_pair.h"
#include "net/base/io_buffer.h"
#include "net/base/ip_address.h"
#include "net/base/net_errors.h"
#include "net/socket/stream_socket.h"

namespace net {
namespace {

// https://github.com/anytls/anytls-go/blob/main/docs/protocol.md
constexpr uint8_t kWaste = 0;
constexpr uint8_t kSyn = 1;
constexpr uint8_t kPush = 2;
constexpr uint8_t kFin = 3;
constexpr uint8_t kSettings = 4;
constexpr uint8_t kAlert = 5;
constexpr uint8_t kUpdatePadding = 6;
constexpr uint8_t kSynAck = 7;
constexpr uint8_t kHeartRequest = 8;
constexpr uint8_t kHeartResponse = 9;
constexpr uint8_t kServerSettings = 10;
constexpr uint32_t kStream = 1;
constexpr size_t kHeaderLength = 7;
constexpr size_t kMaxFrameData = std::numeric_limits<uint16_t>::max();
constexpr int kMaxFrameSize = kHeaderLength + kMaxFrameData;
constexpr size_t kAuthPadding = 30;
constexpr int kWireReadSize = 16 * 1024;
constexpr int kPaddingCheck = -1;
constexpr size_t kMaxPaddingRanges = 16;
constexpr unsigned int kMaxPaddingPackets = 128;

constexpr std::string_view kDefaultPadding =
    "stop=8\n"
    "0=30-30\n"
    "1=100-400\n"
    "2=400-500,c,500-1000,c,500-1000,c,500-1000,c,500-1000\n"
    "3=9-9,500-1000\n"
    "4=500-1000\n"
    "5=500-1000\n"
    "6=500-1000\n"
    "7=500-1000";
// MD5 of kDefaultPadding is only a protocol scheme identifier.
constexpr std::string_view kClientSettings =
    "v=2\nclient=Xenon\npadding-md5=75cff2ad89aadf5e257059ee571ebe11";

void Append(std::vector<uint8_t>& out, base::span<const uint8_t> bytes) {
  out.insert(out.end(), bytes.begin(), bytes.end());
}

void AppendHeader(std::vector<uint8_t>& out,
                  uint8_t command,
                  uint32_t stream,
                  uint16_t size) {
  out.push_back(command);
  Append(out, base::U32ToBigEndian(stream));
  Append(out, base::U16ToBigEndian(size));
}

void AppendFrame(std::vector<uint8_t>& out,
                 uint8_t command,
                 uint32_t stream,
                 base::span<const uint8_t> bytes = {}) {
  CHECK_LE(bytes.size(), kMaxFrameData);
  AppendHeader(out, command, stream, static_cast<uint16_t>(bytes.size()));
  Append(out, bytes);
}

void AppendWaste(std::vector<uint8_t>& out, size_t bytes) {
  CHECK_LE(bytes, kMaxFrameData);
  AppendHeader(out, kWaste, 0, static_cast<uint16_t>(bytes));
  out.resize(out.size() + bytes, 0);
}

std::vector<uint8_t> EncodeDestination(const HostPortPair& destination) {
  const std::string& host = destination.host();
  if (host.empty() || destination.port() == 0 || host.size() > 255) {
    return {};
  }
  std::vector<uint8_t> result;
  IPAddress address;
  if (address.AssignFromIPLiteral(host) ||
      ParseURLHostnameToAddress(host, &address)) {
    result.push_back(address.IsIPv4() ? 1 : 4);
    Append(result, address.bytes().span());
  } else {
    result.push_back(3);
    result.push_back(static_cast<uint8_t>(host.size()));
    Append(result, base::as_byte_span(host));
  }
  Append(result, base::U16ToBigEndian(destination.port()));
  return result;
}

}  // namespace

class LeafAnyTlsSession::WriteBuffer : public IOBuffer {
 public:
  WriteBuffer() = default;
  explicit WriteBuffer(std::vector<uint8_t> bytes) : storage_(std::move(bytes)) {
    SetSpan(storage_);
  }

  void AssignPushFrame(base::span<const uint8_t> payload) {
    ClearSpan();
    storage_.resize(kHeaderLength + payload.size());
    SetSpan(storage_);
    span()[0] = kPush;
    span().subspan<1, 4>().copy_from(base::U32ToBigEndian(kStream));
    span().subspan<5, 2>().copy_from(base::U16ToBigEndian(payload.size()));
    span().subspan(kHeaderLength).copy_from(payload);
  }

  void Consume(int size) { SetSpan(span().subspan(static_cast<size_t>(size))); }

 private:
  ~WriteBuffer() override { ClearSpan(); }

  std::vector<uint8_t> storage_;
};

LeafAnyTlsSession::LeafAnyTlsSession(StreamSocket& transport,
                                     NetworkTrafficAnnotationTag annotation)
    : transport_(transport), traffic_annotation_(annotation) {
  ApplyPaddingScheme(kDefaultPadding);
}

LeafAnyTlsSession::~LeafAnyTlsSession() = default;

int LeafAnyTlsSession::Connect(std::string_view password,
                               const HostPortPair& destination,
                               CompletionOnceCallback callback) {
  CHECK(!connect_callback_ && !open_);
  const auto address = EncodeDestination(destination);
  if (password.empty() || address.empty()) {
    return ERR_INVALID_ARGUMENT;
  }
  std::vector<uint8_t> auth;
  Append(auth, crypto::hash::Sha256(password));
  Append(auth, base::U16ToBigEndian(kAuthPadding));
  auth.resize(auth.size() + kAuthPadding, 0);
  QueueWrite(std::move(auth), traffic_annotation_);

  std::vector<uint8_t> startup;
  AppendFrame(startup, kSettings, 0, base::as_byte_span(kClientSettings));
  AppendFrame(startup, kSyn, kStream);
  AppendFrame(startup, kPush, kStream, address);
  QueuePaddedWrite(std::move(startup), traffic_annotation_,
                   TakePaddingPattern());

  const int result = PumpConnect();
  if (result == ERR_IO_PENDING) {
    connect_callback_ = std::move(callback);
  }
  return result;
}

int LeafAnyTlsSession::Read(IOBuffer* buffer,
                            int length,
                            CompletionOnceCallback callback) {
  CHECK(!read_callback_ && !user_read_);
  if (length <= 0) {
    return ERR_INVALID_ARGUMENT;
  }
  user_read_ = buffer;
  user_read_length_ = length;
  const int result = PumpRead();
  if (result == ERR_IO_PENDING) {
    read_callback_ = std::move(callback);
  } else {
    user_read_.reset();
  }
  return result;
}

int LeafAnyTlsSession::Write(IOBuffer* buffer,
                             int length,
                             CompletionOnceCallback callback,
                             NetworkTrafficAnnotationTag annotation) {
  CHECK(!write_callback_);
  if (error_) {
    return error_;
  }
  if (!IsOpen()) {
    return ERR_CONNECTION_CLOSED;
  }
  if (length <= 0) {
    return ERR_INVALID_ARGUMENT;
  }
  const auto bytes = buffer->first(std::min<size_t>(length, kMaxFrameData));
  const auto pattern = TakePaddingPattern();
  if (pattern.empty()) {
    if (!write_frame_) {
      write_frame_ = base::MakeRefCounted<WriteBuffer>();
    }
    // A user write completes after its frame leaves the transport queue.
    write_frame_->AssignPushFrame(bytes);
    writes_.push_back({write_frame_, annotation});
  } else {
    std::vector<uint8_t> frame;
    frame.reserve(kHeaderLength + bytes.size());
    AppendFrame(frame, kPush, kStream, bytes);
    QueuePaddedWrite(std::move(frame), annotation, pattern);
  }
  const int result = DrainWrites();
  if (result == ERR_IO_PENDING) {
    user_write_length_ = static_cast<int>(bytes.size());
    write_callback_ = std::move(callback);
  }
  return result == OK ? static_cast<int>(bytes.size()) : result;
}

bool LeafAnyTlsSession::IsOpen() const {
  return open_ && !stream_closed_ && !transport_eof_ && !error_;
}

bool LeafAnyTlsSession::IsIdle() const {
  return IsOpen() && !reading_ && read_offset_ == read_end_ && writes_.empty();
}

void LeafAnyTlsSession::QueueWrite(std::vector<uint8_t> bytes,
                                   NetworkTrafficAnnotationTag annotation) {
  writes_.push_back(
      {base::MakeRefCounted<WriteBuffer>(std::move(bytes)), annotation});
}

void LeafAnyTlsSession::QueuePaddedWrite(
    std::vector<uint8_t> bytes,
    NetworkTrafficAnnotationTag annotation,
    base::span<const PaddingRange> pattern) {
  size_t offset = 0;
  for (const auto& [min, max] : pattern) {
    auto remaining = base::span(bytes).subspan(offset);
    if (min == kPaddingCheck) {
      if (remaining.empty()) {
        break;
      }
      continue;
    }
    const size_t target = base::RandIntInclusive(min, max);
    const auto prefix = remaining.first(std::min(remaining.size(), target));
    std::vector<uint8_t> record(prefix.begin(), prefix.end());
    if (prefix.empty()) {
      AppendWaste(record, target);
    } else if (target - prefix.size() > kHeaderLength) {
      AppendWaste(record, target - prefix.size() - kHeaderLength);
    }
    offset += prefix.size();
    QueueWrite(std::move(record), annotation);
  }
  if (offset) {
    bytes.erase(bytes.begin(), bytes.begin() + offset);
  }
  if (!bytes.empty()) {
    QueueWrite(std::move(bytes), annotation);
  }
}

base::span<const LeafAnyTlsSession::PaddingRange>
LeafAnyTlsSession::TakePaddingPattern() {
  const unsigned int packet = packet_;
  if (packet_ < kMaxPaddingPackets) {
    ++packet_;
  }
  if (packet < padding_stop_) {
    const auto pattern = padding_.find(packet);
    if (pattern != padding_.end()) {
      return pattern->second;
    }
  }
  return {};
}

void LeafAnyTlsSession::ApplyPaddingScheme(std::string_view scheme) {
  unsigned int stop = 0;
  bool has_stop = false;
  decltype(padding_) parsed;
  for (const auto line : base::SplitStringPiece(
           scheme, "\n", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
    const size_t equal = line.find('=');
    if (equal == std::string_view::npos) {
      continue;
    }
    const auto key = line.substr(0, equal);
    const auto value = line.substr(equal + 1);
    if (key == "stop") {
      if (!base::StringToUint(value, &stop) || stop > kMaxPaddingPackets) {
        return;
      }
      has_stop = true;
      continue;
    }
    unsigned int packet;
    if (!base::StringToUint(key, &packet) || packet >= kMaxPaddingPackets) {
      continue;
    }
    std::vector<PaddingRange> ranges;
    for (const auto range : base::SplitStringPiece(
             value, ",", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY)) {
      if (ranges.size() == kMaxPaddingRanges) {
        return;
      }
      if (range == "c") {
        ranges.emplace_back(kPaddingCheck, kPaddingCheck);
        continue;
      }
      const size_t dash = range.find('-');
      int first;
      int last;
      if (dash != std::string_view::npos &&
          base::StringToInt(range.substr(0, dash), &first) &&
          base::StringToInt(range.substr(dash + 1), &last) && first > 0 &&
          last > 0 && first <= kWireReadSize && last <= kWireReadSize) {
        ranges.emplace_back(std::min(first, last), std::max(first, last));
      }
    }
    if (!ranges.empty()) {
      parsed.insert_or_assign(packet, std::move(ranges));
    }
  }
  if (has_stop) {
    padding_stop_ = stop;
    padding_ = std::move(parsed);
  }
}

int LeafAnyTlsSession::DrainWrites() {
  if (error_) {
    return error_;
  }
  if (writing_) {
    return ERR_IO_PENDING;
  }
  while (!writes_.empty()) {
    auto& next = writes_.front();
    const int result =
        transport_->Write(next.buffer.get(), next.buffer->size(),
                          base::BindOnce(&LeafAnyTlsSession::OnWriteComplete,
                                         weak_factory_.GetWeakPtr()),
                          next.annotation);
    if (result == ERR_IO_PENDING) {
      writing_ = true;
      return result;
    }
    if (result <= 0) {
      return Fail(result == 0 ? ERR_CONNECTION_CLOSED : result);
    }
    next.buffer->Consume(result);
    if (!next.buffer->size()) {
      writes_.pop_front();
    }
  }
  return OK;
}

int LeafAnyTlsSession::PumpConnect() {
  const int result = DrainWrites();
  return result == OK ? PumpRead() : result;
}

int LeafAnyTlsSession::PumpRead() {
  if (error_) {
    return error_;
  }
  if (reading_ || heart_response_pending_) {
    return ERR_IO_PENDING;
  }
  for (;;) {
    const int parsed = ConsumeFrames();
    if (parsed != OK) {
      return parsed;
    }
    if (heart_response_pending_) {
      return ERR_IO_PENDING;
    }
    if (!user_read_ && open_) {
      return OK;
    }
    if (payload_remaining_) {
      const size_t size = std::min<size_t>(payload_remaining_, user_read_length_);
      user_read_->first(size).copy_from(UnreadData().first(size));
      read_offset_ += size;
      payload_remaining_ -= size;
      return static_cast<int>(size);
    }
    if (stream_closed_ || transport_eof_) {
      if (!open_) {
        return Fail(ERR_TUNNEL_CONNECTION_FAILED);
      }
      return UnreadData().empty() ? OK : Fail(ERR_INVALID_RESPONSE);
    }
    PrepareReadBuffer();
    const int result =
        transport_->Read(wire_read_.get(),
                         std::min(wire_read_->size(), kWireReadSize),
                         base::BindOnce(&LeafAnyTlsSession::OnReadComplete,
                                        weak_factory_.GetWeakPtr()));
    if (result == ERR_IO_PENDING) {
      reading_ = true;
      return result;
    }
    if (result < 0) {
      return Fail(result);
    }
    transport_eof_ = result == 0;
    read_end_ += result;
  }
}

void LeafAnyTlsSession::OnWriteComplete(int result) {
  writing_ = false;
  if (result <= 0) {
    Fail(result == 0 ? ERR_CONNECTION_CLOSED : result);
    return;
  }
  auto& front = writes_.front().buffer;
  front->Consume(result);
  if (!front->size()) {
    writes_.pop_front();
  }
  const int next = DrainWrites();
  if (next != OK) {
    return;
  }
  const bool resume_read = std::exchange(heart_response_pending_, false);
  const auto alive = weak_factory_.GetWeakPtr();
  if (write_callback_) {
    const int length = std::exchange(user_write_length_, 0);
    std::move(write_callback_).Run(length);
  }
  if (!alive || (!connect_callback_ && !(resume_read && read_callback_))) {
    return;
  }
  const int read_result = PumpRead();
  if (read_result == ERR_IO_PENDING) {
    return;
  }
  if (connect_callback_) {
    std::move(connect_callback_).Run(read_result);
  } else {
    CompleteRead(read_result);
  }
}

void LeafAnyTlsSession::OnReadComplete(int result) {
  reading_ = false;
  if (result < 0) {
    Fail(result);
    return;
  }
  transport_eof_ = result == 0;
  read_end_ += result;
  const int next = PumpRead();
  if (next == ERR_IO_PENDING) {
    return;
  }
  if (connect_callback_) {
    std::move(connect_callback_).Run(next);
  } else {
    CompleteRead(next);
  }
}

base::span<const uint8_t> LeafAnyTlsSession::UnreadData() const {
  if (!wire_read_) {
    return {};
  }
  return wire_read_->everything().subspan(read_offset_,
                                         read_end_ - read_offset_);
}

void LeafAnyTlsSession::PrepareReadBuffer() {
  if (!wire_read_) {
    wire_read_ = base::MakeRefCounted<GrowableIOBuffer>();
    wire_read_->SetCapacity(kWireReadSize);
    return;
  }
  if (read_offset_ == read_end_) {
    read_offset_ = 0;
    read_end_ = 0;
  } else if (read_end_ == static_cast<size_t>(wire_read_->capacity())) {
    if (read_offset_) {
      const auto unread = UnreadData();
      wire_read_->everything().copy_prefix_from(unread);
      read_end_ = unread.size();
      read_offset_ = 0;
    } else {
      wire_read_->SetCapacity(std::min(wire_read_->capacity() * 2,
                                       kMaxFrameSize));
    }
  }
  const int offset = static_cast<int>(read_end_);
  if (wire_read_->offset() != offset) {
    wire_read_->set_offset(offset);
  }
}

int LeafAnyTlsSession::ConsumeFrames() {
  while (!payload_remaining_ && !stream_closed_) {
    const auto remaining = UnreadData();
    if (remaining.size() < kHeaderLength) {
      break;
    }
    const size_t length = base::U16FromBigEndian(remaining.subspan<5, 2>());
    if (remaining.size() < kHeaderLength + length) {
      break;
    }
    const uint8_t command = remaining[0];
    const uint32_t stream = base::U32FromBigEndian(remaining.subspan<1, 4>());
    if (command == kPush) {
      if (stream != kStream || !open_) {
        return Fail(ERR_INVALID_RESPONSE);
      }
      // Complete payloads stay in the read buffer until copied to the caller.
      read_offset_ += kHeaderLength;
      payload_remaining_ = length;
      continue;
    }
    const int result =
        HandleFrame(command, stream, remaining.subspan(kHeaderLength, length));
    if (result != OK) {
      return result;
    }
    read_offset_ += kHeaderLength + length;
    if (command == kSynAck || heart_response_pending_) {
      break;
    }
  }
  if (stream_closed_) {
    // FIN is the end of this stream, even if the peer leaves its TLS session
    // open for additional streams. Only this session's first stream is used.
    read_offset_ = read_end_;
  }
  return OK;
}

int LeafAnyTlsSession::HandleFrame(uint8_t command,
                                   uint32_t stream,
                                   base::span<const uint8_t> data) {
  switch (command) {
    case kWaste:
      return OK;
    case kServerSettings:
      return stream == 0 ? OK : Fail(ERR_INVALID_RESPONSE);
    case kUpdatePadding:
      if (stream != 0) {
        return Fail(ERR_INVALID_RESPONSE);
      }
      ApplyPaddingScheme(base::as_string_view(data));
      return OK;
    case kAlert:
      return Fail(ERR_TUNNEL_CONNECTION_FAILED);
    case kSynAck:
      if (stream != kStream || open_) {
        return Fail(ERR_INVALID_RESPONSE);
      }
      if (!data.empty()) {
        return Fail(ERR_TUNNEL_CONNECTION_FAILED);
      }
      open_ = true;
      return OK;
    case kFin:
      if (stream != kStream || !data.empty()) {
        return Fail(ERR_INVALID_RESPONSE);
      }
      stream_closed_ = true;
      return OK;
    case kHeartRequest: {
      if (!data.empty()) {
        return Fail(ERR_INVALID_RESPONSE);
      }
      std::vector<uint8_t> response;
      AppendFrame(response, kHeartResponse, stream);
      QueuePaddedWrite(std::move(response), traffic_annotation_,
                       TakePaddingPattern());
      const int result = DrainWrites();
      if (result == ERR_IO_PENDING) {
        // Stop consuming frames until this reply is written. A peer sending
        // heartbeats faster than the TLS socket can write cannot grow the
        // queue.
        heart_response_pending_ = true;
        return OK;
      }
      return result;
    }
    case kHeartResponse:
      return data.empty() ? OK : Fail(ERR_INVALID_RESPONSE);
    default:
      return Fail(ERR_INVALID_RESPONSE);
  }
}

int LeafAnyTlsSession::Fail(int error) {
  if (!error_) {
    error_ = error;
    transport_->Disconnect();
    if (connect_callback_ || read_callback_ || write_callback_) {
      // Keep read and write completions independent. Either callback can
      // destroy the outer socket and cancel the other operation.
      base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
          FROM_HERE, base::BindOnce(&LeafAnyTlsSession::NotifyFailure,
                                    weak_factory_.GetWeakPtr()));
    }
  }
  return error_;
}

void LeafAnyTlsSession::NotifyFailure() {
  const auto alive = weak_factory_.GetWeakPtr();
  const int result = error_;
  if (connect_callback_) {
    std::move(connect_callback_).Run(result);
    return;
  }
  if (read_callback_) {
    CompleteRead(result);
  }
  if (alive && write_callback_) {
    std::move(write_callback_).Run(result);
  }
}

void LeafAnyTlsSession::CompleteRead(int result) {
  user_read_.reset();
  if (read_callback_) {
    std::move(read_callback_).Run(result);
  }
}

}  // namespace net
