// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef NET_SOCKET_LEAF_CLIENT_SOCKET_H_
#define NET_SOCKET_LEAF_CLIENT_SOCKET_H_

#include <stdint.h>

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "base/containers/span.h"
#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "build/buildflag.h"
#include "net/base/completion_once_callback.h"
#include "net/base/io_buffer.h"
#include "net/base/host_port_pair.h"
#include "net/base/net_export.h"
#include "net/log/net_log_with_source.h"
#include "net/net_buildflags.h"
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
#include "net/socket/chromium_leaf_vless_handshake.h"
#include "net/socket/leaf_vmess_engine.h"
#endif
#include "net/socket/leaf_outbound_protocol.h"
#include "net/socket/stream_socket.h"
#include "net/traffic_annotation/network_traffic_annotation.h"

namespace net {

class LeafAnyTlsSession;

// StreamSocket: TCP (and optional WebSocket-framed) VLESS outbound handshake on
// the transport matches SOCKS5ClientSocket — async Read/Write, no raw
// PlatformSocketDescriptor.
class NET_EXPORT_PRIVATE LeafClientSocket : public StreamSocket {
 public:
  LeafClientSocket(std::unique_ptr<StreamSocket> transport_socket,
                   const HostPortPair& destination,
                   LeafOutboundProtocol protocol,
                   std::string leaf_credential,
                   std::string leaf_uri_query,
                   std::string leaf_uri_fragment,
                   std::string leaf_proxy_authority_host,
                   const NetworkTrafficAnnotationTag& traffic_annotation);

  LeafClientSocket(const LeafClientSocket&) = delete;
  LeafClientSocket& operator=(const LeafClientSocket&) = delete;

  ~LeafClientSocket() override;

  int Connect(CompletionOnceCallback callback) override;
  void Disconnect() override;
  bool IsConnected() const override;
  bool IsConnectedAndIdle() const override;
  const NetLogWithSource& NetLog() const override;
  bool WasEverUsed() const override;
  NextProto GetNegotiatedProtocol() const override;
  bool GetSSLInfo(SSLInfo* ssl_info) override;
  int64_t GetTotalReceivedBytes() const override;
  void ApplySocketTag(const SocketTag& tag) override;

  int Read(IOBuffer* buf,
           int buf_len,
           CompletionOnceCallback callback) override;
  int ReadIfReady(IOBuffer* buf,
                  int buf_len,
                  CompletionOnceCallback callback) override;
  int CancelReadIfReady() override;
  int Write(IOBuffer* buf,
            int buf_len,
            CompletionOnceCallback callback,
            const NetworkTrafficAnnotationTag& traffic_annotation) override;

  int SetReceiveBufferSize(int32_t size) override;
  int SetSendBufferSize(int32_t size) override;

  int GetPeerAddress(IPEndPoint* address) const override;
  int GetLocalAddress(IPEndPoint* address) const override;

 private:
  enum class HandshakeState {
    kNone = 0,
    kTcpWriteVless,
    kTcpWriteVlessComplete,
    kWsWriteHttp,
    kWsWriteHttpComplete,
    kWsReadHeaders,
    kWsReadHeadersComplete,
    kWsWriteFrameComplete,
  };

  bool HasBufferedInput() const;
  bool NeedsFramedRead() const;
  int ReadWsHeader(base::span<const uint8_t> input);
  size_t SkipVlessResponse(base::span<const uint8_t> input);
  int PumpFramedRead();
  void OnFramedRead(int result);
  int FinishFramedRead(int result);
  int FlushFramedWrites(NetworkTrafficAnnotationTag annotation);
  void OnFramedWrite(NetworkTrafficAnnotationTag annotation, int result);
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
  void OnAnyTlsConnectComplete(int result);
  int FinishAnyTlsConnect(int result);
#endif

  void OnHandshakeIOComplete(int result);
  int DoHandshakeLoop(int result);

  std::unique_ptr<StreamSocket> transport_socket_;
  HostPortPair destination_;
  const LeafOutboundProtocol protocol_;
  std::array<uint8_t, 16> vless_uuid_{};
  bool use_vision_ = false;
  const std::string leaf_credential_;
  std::string leaf_uri_query_;
  std::string leaf_uri_fragment_;
  std::string leaf_proxy_authority_host_;
  NetworkTrafficAnnotationTag traffic_annotation_;
  NetLogWithSource net_log_;
  bool completed_handshake_ = false;

  HandshakeState handshake_state_ = HandshakeState::kNone;
  CompletionOnceCallback user_connect_callback_;
  base::RepeatingCallback<void(int)> handshake_io_callback_;

  scoped_refptr<DrainableIOBuffer> handshake_write_buf_;
  scoped_refptr<IOBufferWithSize> handshake_read_buf_;
  std::string handshake_http_headers_;
  std::vector<uint8_t> handshake_vless_hdr_;
  std::string handshake_type_;
  std::string handshake_ws_http_str_;
  std::string expected_ws_accept_;
  // TCP reads, WebSocket frames and WS continuations can all divide the
  // VLESS response. After its prefix, only the addon count remains.
  static constexpr int kVlessVersion = -2;
  static constexpr int kVlessAddonLength = -1;
  int vless_response_remaining_ = 0;
  std::vector<uint8_t> pending_plaintext_;
  size_t plaintext_offset_ = 0;
  bool ws_framing_ = false;
  uint64_t ws_frame_bytes_left_ = 0;
  bool ws_in_fragment_message_ = false;
  bool framed_eof_ = false;
  static constexpr int kFramedReadChunk = 32 * 1024;
  static constexpr int kHandshakeHeaderReadChunk = 4096;
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
  std::unique_ptr<LeafAnyTlsSession> anytls_session_;
  std::unique_ptr<LeafVlessVisionParser> vision_parser_;
  std::unique_ptr<chromium_leaf::LeafVmessStreamEngine> vmess_engine_;
#endif
  int framing_error_ = 0;
  scoped_refptr<GrowableIOBuffer> framed_read_buf_;
  size_t framed_read_offset_ = 0;
  scoped_refptr<IOBuffer> framed_user_buf_;
  int framed_user_len_ = 0;
  CompletionOnceCallback pending_read_callback_;

  scoped_refptr<DrainableIOBuffer> framed_write_buf_;
  int framed_write_length_ = 0;
  CompletionOnceCallback framed_write_callback_;

  base::WeakPtrFactory<LeafClientSocket> weak_factory_{this};
};

}  // namespace net

#endif  // NET_SOCKET_LEAF_CLIENT_SOCKET_H_
