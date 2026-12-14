// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef NET_SOCKET_LEAF_ANYTLS_SESSION_H_
#define NET_SOCKET_LEAF_ANYTLS_SESSION_H_

#include <cstdint>
#include <deque>
#include <map>
#include <string_view>
#include <utility>
#include <vector>

#include "base/containers/span.h"
#include "base/memory/raw_ref.h"
#include "base/memory/scoped_refptr.h"
#include "base/memory/weak_ptr.h"
#include "net/base/completion_once_callback.h"
#include "net/base/net_export.h"
#include "net/traffic_annotation/network_traffic_annotation.h"

namespace net {

class DrainableIOBuffer;
class HostPortPair;
class IOBuffer;
class IOBufferWithSize;
class StreamSocket;

// One AnyTLS v2 logical TCP stream over an already connected TLS socket. The
// caller owns the transport and must cancel its I/O when destroying this
// object.
class NET_EXPORT_PRIVATE LeafAnyTlsSession {
 public:
  LeafAnyTlsSession(StreamSocket& transport,
                    NetworkTrafficAnnotationTag traffic_annotation);
  ~LeafAnyTlsSession();

  int Connect(std::string_view password,
              const HostPortPair& destination,
              CompletionOnceCallback callback);
  int Read(IOBuffer* buffer, int length, CompletionOnceCallback callback);
  int Write(IOBuffer* buffer,
            int length,
            CompletionOnceCallback callback,
            NetworkTrafficAnnotationTag traffic_annotation);

  bool IsOpen() const;
  bool IsIdle() const;

 private:
  using PaddingRange = std::pair<int, int>;
  struct PendingWrite {
    scoped_refptr<DrainableIOBuffer> buffer;
    NetworkTrafficAnnotationTag annotation;
  };

  void QueueWrite(std::vector<uint8_t> bytes,
                  NetworkTrafficAnnotationTag annotation);
  void QueuePaddedWrite(std::vector<uint8_t> bytes,
                        NetworkTrafficAnnotationTag annotation);
  void ApplyPaddingScheme(std::string_view scheme);
  int DrainWrites();
  int PumpConnect();
  int PumpRead();
  void OnWriteComplete(int result);
  void OnReadComplete(int result);
  int ConsumeFrames();
  int HandleFrame(uint8_t command, uint32_t stream, base::span<const uint8_t>);
  int Fail(int error);
  void NotifyFailure();
  void CompleteRead(int result);

  const raw_ref<StreamSocket> transport_;
  const NetworkTrafficAnnotationTag traffic_annotation_;
  std::deque<PendingWrite> writes_;
  bool writing_ = false;
  bool reading_ = false;
  bool heart_response_pending_ = false;
  bool open_ = false;
  bool stream_closed_ = false;
  bool transport_eof_ = false;
  int error_ = 0;
  unsigned int packet_ = 1;
  unsigned int padding_stop_ = 0;
  std::map<unsigned int, std::vector<PaddingRange>> padding_;
  std::vector<uint8_t> incoming_;
  std::vector<uint8_t> plaintext_;
  size_t plaintext_offset_ = 0;
  scoped_refptr<IOBufferWithSize> wire_read_;
  scoped_refptr<IOBuffer> user_read_;
  int user_read_length_ = 0;
  int user_write_length_ = 0;
  CompletionOnceCallback connect_callback_;
  CompletionOnceCallback read_callback_;
  CompletionOnceCallback write_callback_;
  base::WeakPtrFactory<LeafAnyTlsSession> weak_factory_{this};
};

}  // namespace net

#endif  // NET_SOCKET_LEAF_ANYTLS_SESSION_H_
