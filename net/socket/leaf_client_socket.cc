// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "net/socket/leaf_client_socket.h"

#include <algorithm>
#include <array>
#include <limits>
#include <utility>

#include "base/base64.h"
#include "base/check_op.h"
#include "base/containers/span.h"
#include "base/functional/bind.h"
#include "base/hash/sha1.h"
#include "base/logging.h"
#include "base/notreached.h"
#include "base/numerics/byte_conversions.h"
#include "base/rand_util.h"
#include "base/strings/escape.h"
#include "base/strings/string_util.h"
#include "build/buildflag.h"
#include "net/base/io_buffer.h"
#include "net/base/net_errors.h"
#include "net/base/proxy_string_util.h"
#include "net/http/http_response_headers.h"
#include "net/net_buildflags.h"
#if BUILDFLAG(ENABLE_WEBSOCKETS)
#include "net/websockets/websocket_frame.h"
#include "net/websockets/websocket_handshake_challenge.h"
#endif
#include "net/socket/chromium_leaf_vless_handshake.h"
#include "net/socket/leaf_anytls_session.h"
#include "net/socket/next_proto.h"
#include "net/socket/socket_tag.h"
#include "net/ssl/ssl_info.h"

namespace net {

namespace {

std::vector<uint8_t> BuildMaskedWsBinaryFrame(base::span<const uint8_t> payload) {
  const uint64_t plen = static_cast<uint64_t>(payload.size());
  if (plen > std::numeric_limits<int>::max() - 14) {
    return {};
  }
  std::vector<uint8_t> frame;
  frame.reserve(payload.size() + 14);
  frame.push_back(0x82);
  uint8_t maskbit = 0x80;
  if (plen < 126) {
    frame.push_back(maskbit | static_cast<uint8_t>(plen));
  } else if (plen <= 0xFFFF) {
    frame.push_back(maskbit | 126);
    frame.push_back(static_cast<uint8_t>((plen >> 8) & 0xff));
    frame.push_back(static_cast<uint8_t>(plen & 0xff));
  } else {
    frame.push_back(maskbit | 127);
    for (int i = 7; i >= 0; --i) {
      frame.push_back(static_cast<uint8_t>((plen >> (8 * i)) & 0xff));
    }
  }
#if BUILDFLAG(ENABLE_WEBSOCKETS)
  const auto mask = GenerateWebSocketMaskingKey();
  frame.insert(frame.end(), mask.key.begin(), mask.key.end());
  const size_t offset = frame.size();
  frame.insert(frame.end(), payload.begin(), payload.end());
  MaskWebSocketFramePayload(mask, 0, base::span(frame).subspan(offset));
#else
  std::array<uint8_t, 4> mask;
  base::RandBytes(mask);
  frame.insert(frame.end(), mask.begin(), mask.end());
  for (size_t i = 0; i < payload.size(); ++i) {
    frame.push_back(static_cast<uint8_t>(payload[i] ^ mask[i % 4]));
  }
#endif
  return frame;
}

}  // namespace

LeafClientSocket::LeafClientSocket(
    std::unique_ptr<StreamSocket> transport_socket,
    const HostPortPair& destination,
    LeafOutboundProtocol protocol,
    std::string leaf_credential,
    std::string leaf_uri_query,
    std::string leaf_uri_fragment,
    std::string leaf_proxy_authority_host,
    const NetworkTrafficAnnotationTag& traffic_annotation)
    : transport_socket_(std::move(transport_socket)),
      destination_(destination),
      protocol_(protocol),
      leaf_credential_(std::move(leaf_credential)),
      leaf_uri_query_(std::move(leaf_uri_query)),
      leaf_uri_fragment_(std::move(leaf_uri_fragment)),
      leaf_proxy_authority_host_(std::move(leaf_proxy_authority_host)),
      traffic_annotation_(traffic_annotation),
      net_log_(transport_socket_->NetLog()),
      handshake_io_callback_(
          base::BindRepeating(&LeafClientSocket::OnHandshakeIOComplete,
          base::Unretained(this))) {}

LeafClientSocket::~LeafClientSocket() {
  Disconnect();
}

int LeafClientSocket::Connect(CompletionOnceCallback callback) {
  DCHECK(transport_socket_);
  DCHECK(user_connect_callback_.is_null());
  if (framing_error_) {
    return framing_error_;
  }
  if (completed_handshake_) {
    return OK;
  }

#if !BUILDFLAG(ENABLE_CHROMIUM_LEAF)
  net_log_.BeginEvent(NetLogEventType::LEAF_PROXY_CONNECT);
  net_log_.EndEventWithNetErrorCode(NetLogEventType::LEAF_PROXY_CONNECT,
                                     ERR_NOT_IMPLEMENTED);
  return ERR_NOT_IMPLEMENTED;
#else

#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
  VLOG(1) << "[LEAF_PROXY] LeafClientSocket::Connect protocol="
          << static_cast<int>(protocol_) << " dest=" << destination_.ToString()
          << " query_len=" << leaf_uri_query_.size()
          << " fragment_len=" << leaf_uri_fragment_.size();
#endif

  net_log_.BeginEvent(NetLogEventType::LEAF_PROXY_CONNECT);

  if (protocol_ == LeafOutboundProtocol::kAnyTls) {
    const auto options = ParseAnyTlsProxyOptions(leaf_uri_query_);
    SSLInfo tls_info;
    if (!options || !transport_socket_->GetSSLInfo(&tls_info) ||
        !tls_info.is_valid() ||
        (!options->skip_certificate_verification &&
         IsCertStatusError(tls_info.cert_status))) {
      return FinishAnyTlsConnect(ERR_PROXY_CONNECTION_FAILED);
    }
    anytls_session_ =
        std::make_unique<LeafAnyTlsSession>(*transport_socket_,
                                            traffic_annotation_);
    const int result = anytls_session_->Connect(
        leaf_credential_, destination_,
        base::BindOnce(&LeafClientSocket::OnAnyTlsConnectComplete,
                       weak_factory_.GetWeakPtr()));
    if (result == ERR_IO_PENDING) {
      user_connect_callback_ = std::move(callback);
      return result;
    }
    return FinishAnyTlsConnect(result);
  }

  if (protocol_ != LeafOutboundProtocol::kVless &&
      protocol_ != LeafOutboundProtocol::kVmess &&
      protocol_ != LeafOutboundProtocol::kTrojan) {
    net_log_.EndEventWithNetErrorCode(NetLogEventType::LEAF_PROXY_CONNECT,
                                      ERR_NOT_IMPLEMENTED);
    return ERR_NOT_IMPLEMENTED;
  }
  if (leaf_credential_.empty()) {
    net_log_.EndEventWithNetErrorCode(NetLogEventType::LEAF_PROXY_CONNECT,
                                      ERR_INVALID_ARGUMENT);
    return ERR_INVALID_ARGUMENT;
  }

  vmess_engine_.reset();
  if (protocol_ == LeafOutboundProtocol::kTrojan) {
    use_vision_ = false;
    vless_uuid_.fill(0);
    handshake_vless_hdr_ = LeafTrojanBuildRelayHandshake(
        leaf_credential_, destination_.host(), destination_.port());
    if (handshake_vless_hdr_.empty()) {
      net_log_.EndEventWithNetErrorCode(NetLogEventType::LEAF_PROXY_CONNECT,
                                        ERR_INVALID_ARGUMENT);
      return ERR_INVALID_ARGUMENT;
    }
    VLOG(1) << "[LEAF_PROXY_DEBUG] LeafClientSocket Trojan relay header built "
            << "dest=" << destination_.ToString()
            << " authority_host=" << leaf_proxy_authority_host_;
  } else {
    std::array<uint8_t, 16> uuid{};
    if (!LeafVlessParseUuid(leaf_credential_, &uuid)) {
      net_log_.EndEventWithNetErrorCode(NetLogEventType::LEAF_PROXY_CONNECT,
                                        ERR_INVALID_ARGUMENT);
      return ERR_INVALID_ARGUMENT;
    }
    vless_uuid_ = uuid;
    if (protocol_ == LeafOutboundProtocol::kVmess) {
      use_vision_ = false;
      std::string cipher = LeafVlessQueryLookup(leaf_uri_query_, "encryption");
      if (cipher.empty()) {
        cipher = LeafVlessQueryLookup(leaf_uri_query_, "cipher");
      }
      if (cipher.empty()) {
        cipher = "chacha20-poly1305";
      }
      chromium_leaf::VmessSessionMaterial vmess_sess;
      if (!chromium_leaf::LeafVmessBuildClientRequest(
              uuid, destination_.host(), destination_.port(), cipher,
              &handshake_vless_hdr_, &vmess_sess)) {
        net_log_.EndEventWithNetErrorCode(NetLogEventType::LEAF_PROXY_CONNECT,
                                          ERR_INVALID_ARGUMENT);
        return ERR_INVALID_ARGUMENT;
      }
      vmess_engine_ =
          std::make_unique<chromium_leaf::LeafVmessStreamEngine>(vmess_sess);
      VLOG(1) << "[LEAF_PROXY_DEBUG] LeafClientSocket VMess client hello built "
              << "dest=" << destination_.ToString() << " cipher=" << cipher
              << " authority_host=" << leaf_proxy_authority_host_
              << " underlying_negotiated_alpn="
              << NextProtoToString(transport_socket_->GetNegotiatedProtocol());
    } else {
      const std::string flow =
          base::ToLowerASCII(LeafVlessQueryLookup(leaf_uri_query_, "flow"));
      use_vision_ = (flow == "xtls-rprx-vision");
      handshake_vless_hdr_ =
          use_vision_ ? LeafVlessBuildVisionRequestHeader(
                            uuid, destination_.host(), destination_.port())
                      : LeafVlessBuildRequestHeader(
                            uuid, destination_.host(), destination_.port());
    }
  }
  if (handshake_vless_hdr_.empty()) {
    net_log_.EndEventWithNetErrorCode(NetLogEventType::LEAF_PROXY_CONNECT,
                                      ERR_INVALID_ARGUMENT);
    return ERR_INVALID_ARGUMENT;
  }

  handshake_type_ =
      base::ToLowerASCII(LeafVlessQueryLookup(leaf_uri_query_, "type"));
  handshake_write_buf_.reset();
  handshake_read_buf_ = nullptr;
  handshake_http_headers_.clear();
  handshake_ws_http_str_.clear();
  ws_framing_ = false;

  if (handshake_type_.empty() || handshake_type_ == "tcp") {
    handshake_state_ = HandshakeState::kTcpWriteVless;
  } else if (handshake_type_ == "ws") {
    std::string ws_host = LeafVlessQueryLookup(leaf_uri_query_, "host");
    if (ws_host.empty()) {
      ws_host = leaf_proxy_authority_host_;
    }
    std::string path = base::UnescapeURLComponent(
        LeafVlessQueryLookup(leaf_uri_query_, "path"),
        base::UnescapeRule::NORMAL | base::UnescapeRule::SPACES |
            base::UnescapeRule::PATH_SEPARATORS);
    if (path.empty()) {
      path = "/";
    }
    if (path[0] != '/') {
      path.insert(path.begin(), '/');
    }
    std::array<uint8_t, 16> key_raw{};
    base::RandBytes(key_raw);
    const std::string sec_key = base::Base64Encode(key_raw);
#if BUILDFLAG(ENABLE_WEBSOCKETS)
    expected_ws_accept_ = ComputeSecWebSocketAccept(sec_key);
#else
    expected_ws_accept_ = base::Base64Encode(base::SHA1Hash(
        base::as_byte_span(sec_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11")));
#endif
    // Xray: headers from streamSettings; URI can carry useragent=/origin= for parity.
    std::string ws_ua = LeafVlessQueryLookup(leaf_uri_query_, "useragent");
    if (ws_ua.empty()) {
      ws_ua = LeafVlessQueryLookup(leaf_uri_query_, "userAgent");
    }
    std::string ws_origin = LeafVlessQueryLookup(leaf_uri_query_, "origin");
    handshake_ws_http_str_ = LeafVlessBuildWebSocketUpgradeRequest(
        path, ws_host, sec_key, ws_ua, ws_origin);
    handshake_state_ = HandshakeState::kWsWriteHttp;
  } else {
    net_log_.EndEventWithNetErrorCode(NetLogEventType::LEAF_PROXY_CONNECT,
                                      ERR_NOT_IMPLEMENTED);
    return ERR_NOT_IMPLEMENTED;
  }

  int rv = DoHandshakeLoop(OK);
  if (rv == ERR_IO_PENDING) {
    user_connect_callback_ = std::move(callback);
  } else {
    net_log_.EndEventWithNetErrorCode(NetLogEventType::LEAF_PROXY_CONNECT, rv);
    if (rv == OK) {
      completed_handshake_ = true;
      if (handshake_type_ == "ws") {
        ws_framing_ = true;
      }
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
      if (protocol_ == LeafOutboundProtocol::kVless && use_vision_) {
        vision_parser_ =
            std::make_unique<LeafVlessVisionParser>(vless_uuid_);
      }
#endif
    }
  }
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
  VLOG(1) << "[LEAF_PROXY] LeafClientSocket::Connect handshake "
          << "rv=" << rv
          << (rv == ERR_IO_PENDING ? " (ERR_IO_PENDING async)" : "")
          << " ws_framing=" << ws_framing_;
#endif
  return rv;
#endif  // BUILDFLAG(ENABLE_CHROMIUM_LEAF)
}

void LeafClientSocket::OnHandshakeIOComplete(int result) {
  int rv = DoHandshakeLoop(result);
  if (rv != ERR_IO_PENDING) {
    net_log_.EndEventWithNetErrorCode(NetLogEventType::LEAF_PROXY_CONNECT, rv);
    // Set state BEFORE invoking the callback: the callback recipient (e.g.
    // SSLClientSocket) may immediately call Read()/Write() on this socket,
    // which check completed_handshake_.
    if (rv == OK) {
      completed_handshake_ = true;
      if (handshake_type_ == "ws") {
        ws_framing_ = true;
      }
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
      if (protocol_ == LeafOutboundProtocol::kVless && use_vision_) {
        vision_parser_ =
            std::make_unique<LeafVlessVisionParser>(vless_uuid_);
      }
#endif
    }
    handshake_state_ = HandshakeState::kNone;
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
    VLOG(1) << "[LEAF_PROXY] LeafClientSocket handshake async done "
             << "rv=" << rv << " ws_framing=" << ws_framing_;
#endif
    if (!user_connect_callback_.is_null()) {
      std::move(user_connect_callback_).Run(rv);
    }
  }
}

int LeafClientSocket::DoHandshakeLoop(int result) {
  int rv = result;
  DCHECK_NE(handshake_state_, HandshakeState::kNone);

  do {
    HandshakeState state = handshake_state_;
    handshake_state_ = HandshakeState::kNone;
    switch (state) {
      case HandshakeState::kTcpWriteVless: {
        DCHECK_EQ(OK, rv);
        if (!handshake_write_buf_) {
          auto vb =
              base::MakeRefCounted<VectorIOBuffer>(std::move(handshake_vless_hdr_));
          const int sz = static_cast<int>(vb->size());
          handshake_write_buf_ =
              base::MakeRefCounted<DrainableIOBuffer>(std::move(vb), sz);
        }
        handshake_state_ = HandshakeState::kTcpWriteVlessComplete;
        rv = transport_socket_->Write(
            handshake_write_buf_.get(), handshake_write_buf_->BytesRemaining(),
            handshake_io_callback_, traffic_annotation_);
        break;
      }
      case HandshakeState::kTcpWriteVlessComplete: {
        if (rv <= 0) {
          return rv == 0 ? ERR_CONNECTION_CLOSED : rv;
        }
        handshake_write_buf_->DidConsume(rv);
        if (handshake_write_buf_->BytesRemaining() > 0) {
          handshake_state_ = HandshakeState::kTcpWriteVless;
          rv = OK;
          break;
        }
        handshake_write_buf_.reset();
        // VLESS: server may defer bytes until dest speaks; strip 2-byte (+addon)
        // response on first Read. VMess: response is AEAD-framed — do not strip.
        if (protocol_ == LeafOutboundProtocol::kVless && !use_vision_) {
          vless_response_remaining_ = kVlessVersion;
        }
        return OK;
      }

      case HandshakeState::kWsWriteHttp: {
        DCHECK_EQ(OK, rv);
        if (!handshake_write_buf_) {
          std::vector<uint8_t> bytes(handshake_ws_http_str_.begin(),
                                    handshake_ws_http_str_.end());
          handshake_ws_http_str_.clear();
          auto vb = base::MakeRefCounted<VectorIOBuffer>(std::move(bytes));
          const int sz = static_cast<int>(vb->size());
          handshake_write_buf_ =
              base::MakeRefCounted<DrainableIOBuffer>(std::move(vb), sz);
        }
        handshake_state_ = HandshakeState::kWsWriteHttpComplete;
        rv = transport_socket_->Write(
            handshake_write_buf_.get(), handshake_write_buf_->BytesRemaining(),
            handshake_io_callback_, traffic_annotation_);
        break;
      }
      case HandshakeState::kWsWriteHttpComplete: {
        if (rv <= 0) {
          return rv == 0 ? ERR_CONNECTION_CLOSED : rv;
        }
        handshake_write_buf_->DidConsume(rv);
        if (handshake_write_buf_->BytesRemaining() > 0) {
          handshake_state_ = HandshakeState::kWsWriteHttp;
          rv = OK;
          break;
        }
        handshake_write_buf_.reset();
        handshake_state_ = HandshakeState::kWsReadHeaders;
        rv = OK;
        break;
      }
      case HandshakeState::kWsReadHeaders: {
        DCHECK_EQ(OK, rv);
        handshake_read_buf_ =
            base::MakeRefCounted<IOBufferWithSize>(kHandshakeHeaderReadChunk);
        handshake_state_ = HandshakeState::kWsReadHeadersComplete;
        rv = transport_socket_->Read(
            handshake_read_buf_.get(), kHandshakeHeaderReadChunk,
            handshake_io_callback_);
        break;
      }
      case HandshakeState::kWsReadHeadersComplete: {
        if (rv < 0) {
          return rv;
        }
        if (rv == 0) {
          return ERR_CONNECTION_CLOSED;
        }
        handshake_http_headers_.append(handshake_read_buf_->data(),
                                       static_cast<size_t>(rv));
        if (handshake_http_headers_.size() > 512 * 1024) {
          return ERR_FAILED;
        }
        const size_t sep = handshake_http_headers_.find("\r\n\r\n");
        if (sep == std::string::npos) {
          handshake_state_ = HandshakeState::kWsReadHeaders;
          rv = OK;
          break;
        }
        // TLS may coalesce 101 headers with the first WebSocket frame; bytes
        // after the header terminator belong in the framing reader, not here.
        if (sep + 4 < handshake_http_headers_.size()) {
          const auto tail =
              base::as_byte_span(handshake_http_headers_).subspan(sep + 4);
          framed_read_buf_ = base::MakeRefCounted<GrowableIOBuffer>();
          framed_read_buf_->SetCapacity(kFramedReadChunk);
          framed_read_buf_->span().copy_prefix_from(tail);
          framed_read_buf_->DidConsume(static_cast<int>(tail.size()));
        }
        handshake_read_buf_.reset();
        auto headers = HttpResponseHeaders::TryToCreate(
            std::string_view(handshake_http_headers_).substr(0, sep + 4));
        handshake_http_headers_.clear();
        if (!headers || headers->response_code() != 101 ||
            !headers->HasHeaderValue("Connection", "Upgrade") ||
            !headers->HasHeaderValue("Upgrade", "websocket") ||
            headers->GetNormalizedHeader("Sec-WebSocket-Accept") !=
                expected_ws_accept_) {
          return ERR_INVALID_RESPONSE;
        }
        expected_ws_accept_.clear();
        std::vector<uint8_t> frame =
            BuildMaskedWsBinaryFrame(handshake_vless_hdr_);
        if (frame.empty()) {
          return ERR_INVALID_ARGUMENT;
        }
        auto vb = base::MakeRefCounted<VectorIOBuffer>(std::move(frame));
        const int sz = static_cast<int>(vb->size());
        handshake_write_buf_ =
            base::MakeRefCounted<DrainableIOBuffer>(std::move(vb), sz);
        handshake_vless_hdr_.clear();
        handshake_state_ = HandshakeState::kWsWriteFrameComplete;
        rv = transport_socket_->Write(
            handshake_write_buf_.get(), handshake_write_buf_->BytesRemaining(),
            handshake_io_callback_, traffic_annotation_);
        break;
      }

      case HandshakeState::kWsWriteFrameComplete: {
        if (rv <= 0) {
          return rv == 0 ? ERR_CONNECTION_CLOSED : rv;
        }
        handshake_write_buf_->DidConsume(rv);
        if (handshake_write_buf_->BytesRemaining() > 0) {
          handshake_state_ = HandshakeState::kWsWriteFrameComplete;
          rv = transport_socket_->Write(handshake_write_buf_.get(),
                                        handshake_write_buf_->BytesRemaining(),
                                        handshake_io_callback_,
                                        traffic_annotation_);
          break;
        }
        handshake_write_buf_.reset();
        // VLESS-only: strip short server ack from first WS payload. VMess uses
        // AEAD response; stripping would corrupt the stream (symptom: TLS/H2 to
        // origin fails or random disconnects).
        if (protocol_ == LeafOutboundProtocol::kVless && !use_vision_) {
          vless_response_remaining_ = kVlessVersion;
        }
        VLOG(1) << "[LEAF_PROXY_DEBUG] Leaf WS upgrade complete "
                << "need_strip_vless_ack=" << (vless_response_remaining_ != 0)
                << " leaf_protocol=" << static_cast<int>(protocol_);
        return OK;
      }

      case HandshakeState::kNone:
      default:
        NOTREACHED();
    }
  } while (rv != ERR_IO_PENDING && handshake_state_ != HandshakeState::kNone);

  return rv;
}

#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
void LeafClientSocket::OnAnyTlsConnectComplete(int result) {
  std::move(user_connect_callback_).Run(FinishAnyTlsConnect(result));
}

int LeafClientSocket::FinishAnyTlsConnect(int result) {
  completed_handshake_ = result == OK;
  net_log_.EndEventWithNetErrorCode(NetLogEventType::LEAF_PROXY_CONNECT, result);
  return result;
}
#endif

void LeafClientSocket::Disconnect() {
  completed_handshake_ = false;
  ws_framing_ = false;
  use_vision_ = false;
  vless_uuid_.fill(0);
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
  anytls_session_.reset();
  vision_parser_.reset();
  vmess_engine_.reset();
#endif
  handshake_state_ = HandshakeState::kNone;
  user_connect_callback_.Reset();
  handshake_write_buf_.reset();
  handshake_read_buf_ = nullptr;
  handshake_http_headers_.clear();
  handshake_vless_hdr_.clear();
  handshake_type_.clear();
  handshake_ws_http_str_.clear();
  expected_ws_accept_.clear();
  pending_plaintext_.clear();
  plaintext_offset_ = 0;
  vless_response_remaining_ = 0;
  framing_error_ = OK;
  framed_read_offset_ = 0;
  ws_frame_bytes_left_ = 0;
  ws_in_fragment_message_ = false;
  framed_eof_ = false;
  framed_read_buf_.reset();
  framed_user_buf_.reset();
  pending_read_callback_.Reset();
  framed_write_buf_.reset();
  framed_write_callback_.Reset();
  if (transport_socket_) {
    transport_socket_->Disconnect();
  }
}

bool LeafClientSocket::IsConnected() const {
  if (framed_eof_ || framing_error_) {
    return false;
  }
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
  if (anytls_session_ && !anytls_session_->IsOpen()) {
    return false;
  }
#endif
  return completed_handshake_ && transport_socket_ &&
         transport_socket_->IsConnected();
}

bool LeafClientSocket::IsConnectedAndIdle() const {
  if (framed_eof_ || framing_error_ || !pending_plaintext_.empty() ||
      ws_frame_bytes_left_ || ws_in_fragment_message_ || HasBufferedInput() ||
      framed_user_buf_ || framed_write_buf_) {
    return false;
  }
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
  if (anytls_session_ && !anytls_session_->IsIdle()) {
    return false;
  }
#endif
  return completed_handshake_ && transport_socket_ &&
         transport_socket_->IsConnectedAndIdle();
}

const NetLogWithSource& LeafClientSocket::NetLog() const {
  return net_log_;
}

bool LeafClientSocket::WasEverUsed() const {
  return false;
}

NextProto LeafClientSocket::GetNegotiatedProtocol() const {
  return NextProto::kProtoUnknown;
}

bool LeafClientSocket::GetSSLInfo(SSLInfo* ssl_info) {
  return false;
}

int64_t LeafClientSocket::GetTotalReceivedBytes() const {
  return 0;
}

void LeafClientSocket::ApplySocketTag(const SocketTag& tag) {
  if (transport_socket_) {
    transport_socket_->ApplySocketTag(tag);
  }
}

bool LeafClientSocket::HasBufferedInput() const {
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
  if (vmess_engine_ && vmess_engine_->HasPartialResponse()) {
    return true;
  }
#endif
  return framed_read_buf_ &&
         framed_read_buf_->span_before_offset().size() != framed_read_offset_;
}

bool LeafClientSocket::NeedsFramedRead() const {
  return ws_framing_ || use_vision_ || vless_response_remaining_ ||
         protocol_ == LeafOutboundProtocol::kVmess ||
         !pending_plaintext_.empty() || HasBufferedInput();
}

// Return the number of consumed bytes, zero for incomplete input, or an error.
// Data frames only need their header in memory, even for a 64-bit length.
int LeafClientSocket::ReadWsHeader(base::span<const uint8_t> input) {
  if (input.size() < 2) {
    return 0;
  }
  // No extensions were negotiated. Only the client sends masked frames.
  if ((input[0] & 0x70) || (input[1] & 0x80)) {
    return ERR_INVALID_RESPONSE;
  }
  const uint8_t opcode = input[0] & 0x0f;
  const bool fin = (input[0] & 0x80) != 0;
  uint64_t length = input[1];
  if (opcode >= 8) {
    if (!fin || length > 125 || opcode > 10 || (opcode == 8 && length == 1)) {
      return ERR_INVALID_RESPONSE;
    }
    if (input.size() < 2 + length) {
      return 0;
    }
    framed_eof_ = opcode == 8;
    return 2 + static_cast<int>(length);
  }
  if (opcode != (ws_in_fragment_message_ ? 0 : 2)) {
    return ERR_INVALID_RESPONSE;
  }
  int header = 2;
  if (length == 126) {
    if (input.size() < 4) {
      return 0;
    }
    length = base::U16FromBigEndian(input.subspan<2, 2>());
    if (length < 126) {
      return ERR_INVALID_RESPONSE;
    }
    header = 4;
  } else if (length == 127) {
    if (input.size() < 10) {
      return 0;
    }
    length = base::U64FromBigEndian(input.subspan<2, 8>());
    if (length <= 0xffff || (length >> 63)) {
      return ERR_INVALID_RESPONSE;
    }
    header = 10;
  }
  ws_in_fragment_message_ = !fin;
  ws_frame_bytes_left_ = length;
  return header;
}

size_t LeafClientSocket::SkipVlessResponse(base::span<const uint8_t> input) {
  size_t used = 0;
  if (vless_response_remaining_ == kVlessVersion) {
    ++used;
    vless_response_remaining_ = kVlessAddonLength;
  }
  if (vless_response_remaining_ == kVlessAddonLength) {
    if (used == input.size()) {
      return used;
    }
    vless_response_remaining_ = input[used++];
  }
  const size_t addon =
      std::min<size_t>(input.size() - used, vless_response_remaining_);
  vless_response_remaining_ -= static_cast<int>(addon);
  return used + addon;
}

int LeafClientSocket::PumpFramedRead() {
  while (!framed_eof_ && !framing_error_) {
    if (!pending_plaintext_.empty()) {
      const auto bytes =
          base::span(pending_plaintext_).subspan(plaintext_offset_);
      const size_t n = std::min<size_t>(bytes.size(), framed_user_len_);
      framed_user_buf_->first(n).copy_from(bytes.first(n));
      plaintext_offset_ += n;
      if (plaintext_offset_ == pending_plaintext_.size()) {
        pending_plaintext_.clear();
        plaintext_offset_ = 0;
      }
      return static_cast<int>(n);
    }

    auto input =
        framed_read_buf_->span_before_offset().subspan(framed_read_offset_);
    if (ws_framing_ && !ws_frame_bytes_left_) {
      const int header = ReadWsHeader(input);
      if (header < 0) {
        return header;
      }
      if (header > 0) {
        framed_read_offset_ += header;
        continue;
      }
    } else if (!input.empty()) {
      if (ws_framing_) {
        input = input.first(static_cast<size_t>(
            std::min<uint64_t>(input.size(), ws_frame_bytes_left_)));
      }
      size_t consumed = input.size();
      int delivered = 0;
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
      if (vmess_engine_) {
        if (!vmess_engine_->FeedCipherText(input, &pending_plaintext_)) {
          return ERR_INVALID_RESPONSE;
        }
      } else if (use_vision_) {
        pending_plaintext_ = vision_parser_->Feed(input);
        if (vision_parser_->direct_copy_rx() || vision_parser_->vision_done()) {
          // The parser includes the unframed tail of this block in its output.
          // Drain that tail before switching to pass-through reads.
          use_vision_ = false;
          vision_parser_.reset();
        }
      } else
#endif
      {
        // Plain TCP and WS data can be copied straight into the caller's
        // buffer. Leave any excess in the original transport read buffer.
        const size_t skip =
            vless_response_remaining_ ? SkipVlessResponse(input) : 0;
        const size_t n =
            std::min<size_t>(input.size() - skip, framed_user_len_);
        framed_user_buf_->first(n).copy_from(input.subspan(skip, n));
        consumed = skip + n;
        delivered = static_cast<int>(n);
      }
      framed_read_offset_ += consumed;
      if (ws_framing_) {
        ws_frame_bytes_left_ -= consumed;
      }
      if (delivered) {
        return delivered;
      }
      continue;
    }

    // Only a partial WS header or control frame can be left at this point.
    if (framed_read_offset_) {
      framed_read_buf_->everything().copy_prefix_from(input);
      framed_read_buf_->set_offset(static_cast<int>(input.size()));
      framed_read_offset_ = 0;
    }
    const int rv = transport_socket_->Read(
        framed_read_buf_.get(), framed_read_buf_->size(),
        base::BindOnce(&LeafClientSocket::OnFramedRead,
                       weak_factory_.GetWeakPtr()));
    if (rv <= 0) {
      return rv;
    }
    framed_read_buf_->DidConsume(rv);
  }
  return framing_error_;
}

int LeafClientSocket::FinishFramedRead(int result) {
  framed_user_buf_.reset();
  if (framing_error_) {
    return framing_error_;
  }
  if (result == 0) {
    if (vless_response_remaining_) {
      result = ERR_CONNECTION_CLOSED;
    } else if (!framed_eof_ &&
               (ws_frame_bytes_left_ || ws_in_fragment_message_ ||
                HasBufferedInput())) {
      result = ERR_INVALID_RESPONSE;
    }
    framed_eof_ = true;
  }
  if (result < 0) {
    framing_error_ = result;
  }
  if (!NeedsFramedRead()) {
    framed_read_buf_.reset();
    framed_read_offset_ = 0;
  }
  return result;
}

void LeafClientSocket::OnFramedRead(int result) {
  if (result > 0) {
    framed_read_buf_->DidConsume(result);
    result = PumpFramedRead();
  }
  if (result != ERR_IO_PENDING) {
    std::move(pending_read_callback_).Run(FinishFramedRead(result));
  }
}

int LeafClientSocket::Read(IOBuffer* buf,
                           int buf_len,
                           CompletionOnceCallback callback) {
  if (!completed_handshake_ || !transport_socket_) {
    return ERR_UNEXPECTED;
  }
  DCHECK(pending_read_callback_.is_null());
  DCHECK(!callback.is_null());
  if (framing_error_ || framed_eof_) {
    return framing_error_;
  }
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
  if (anytls_session_) {
    return anytls_session_->Read(buf, buf_len, std::move(callback));
  }
#endif
  if (!NeedsFramedRead()) {
    return transport_socket_->Read(buf, buf_len, std::move(callback));
  }
  if (buf_len <= 0) {
    return ERR_INVALID_ARGUMENT;
  }
  if (!framed_read_buf_) {
    framed_read_buf_ = base::MakeRefCounted<GrowableIOBuffer>();
    framed_read_buf_->SetCapacity(
        ws_framing_ || use_vision_ || protocol_ == LeafOutboundProtocol::kVmess
            ? kFramedReadChunk
            : 4096);
  }
  framed_user_buf_ = buf;
  framed_user_len_ = buf_len;
  const int rv = PumpFramedRead();
  if (rv == ERR_IO_PENDING) {
    pending_read_callback_ = std::move(callback);
    return rv;
  }
  return FinishFramedRead(rv);
}

int LeafClientSocket::ReadIfReady(IOBuffer* buf,
                                  int buf_len,
                                  CompletionOnceCallback callback) {
  if (!completed_handshake_ || !transport_socket_) {
    return ERR_UNEXPECTED;
  }
  if (framing_error_ || framed_eof_) {
    return framing_error_;
  }
  // Let SocketBIOAdapter fall back to Read() whenever the next bytes may
  // belong to the proxy protocol or are already buffered here.
  if (NeedsFramedRead() || protocol_ == LeafOutboundProtocol::kAnyTls) {
    return ERR_READ_IF_READY_NOT_IMPLEMENTED;
  }
  return transport_socket_->ReadIfReady(buf, buf_len, std::move(callback));
}

int LeafClientSocket::CancelReadIfReady() {
  if (!completed_handshake_ || !transport_socket_) {
    return ERR_UNEXPECTED;
  }
  if (NeedsFramedRead() || protocol_ == LeafOutboundProtocol::kAnyTls) {
    return ERR_READ_IF_READY_NOT_IMPLEMENTED;
  }
  return transport_socket_->CancelReadIfReady();
}

int LeafClientSocket::Write(
    IOBuffer* buf,
    int buf_len,
    CompletionOnceCallback callback,
    const NetworkTrafficAnnotationTag& traffic_annotation) {
  if (!completed_handshake_ || !transport_socket_) {
    return ERR_UNEXPECTED;
  }
  DCHECK(!callback.is_null());
  if (framing_error_ || framed_eof_) {
    return framing_error_ ? framing_error_ : ERR_CONNECTION_CLOSED;
  }
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
  if (anytls_session_) {
    return anytls_session_->Write(buf, buf_len, std::move(callback),
                                  traffic_annotation);
  }
#endif
  if (buf_len <= 0) {
    return ERR_INVALID_ARGUMENT;
  }
  DCHECK(!framed_write_callback_);
  if (protocol_ == LeafOutboundProtocol::kVmess) {
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
    vmess_engine_->QueuePlainText(buf->first(static_cast<size_t>(buf_len)));
#else
    return ERR_NOT_IMPLEMENTED;
#endif
  } else if (ws_framing_) {
    auto frame =
        BuildMaskedWsBinaryFrame(buf->first(static_cast<size_t>(buf_len)));
    if (frame.empty()) {
      return ERR_INVALID_ARGUMENT;
    }
    auto bytes = base::MakeRefCounted<VectorIOBuffer>(std::move(frame));
    framed_write_buf_ =
        base::MakeRefCounted<DrainableIOBuffer>(bytes, bytes->size());
  } else {
    return transport_socket_->Write(buf, buf_len, std::move(callback),
                                    traffic_annotation);
  }
  const int rv = FlushFramedWrites(traffic_annotation);
  if (rv == ERR_IO_PENDING) {
    framed_write_length_ = buf_len;
    framed_write_callback_ = std::move(callback);
  }
  return rv == OK ? buf_len : rv;
}

// Consume synchronous short writes in this loop. Only an actual asynchronous
// write can leave a pending callback, and the caller sees the original
// plaintext length only after every byte of every frame has been accepted.
int LeafClientSocket::FlushFramedWrites(
    NetworkTrafficAnnotationTag annotation) {
  while (!framing_error_ && !framed_eof_) {
    if (!framed_write_buf_) {
#if BUILDFLAG(ENABLE_CHROMIUM_LEAF)
      if (!vmess_engine_) {
        return OK;
      }
      std::vector<uint8_t> frame;
      if (!vmess_engine_->ProduceCipherText(&frame)) {
        framing_error_ = ERR_FAILED;
        return framing_error_;
      }
      if (frame.empty()) {
        return OK;
      }
      if (ws_framing_) {
        frame = BuildMaskedWsBinaryFrame(frame);
      }
      auto bytes = base::MakeRefCounted<VectorIOBuffer>(std::move(frame));
      framed_write_buf_ =
          base::MakeRefCounted<DrainableIOBuffer>(bytes, bytes->size());
#else
      return OK;
#endif
    }
    const int rv = transport_socket_->Write(
        framed_write_buf_.get(), framed_write_buf_->BytesRemaining(),
        base::BindOnce(&LeafClientSocket::OnFramedWrite,
                       weak_factory_.GetWeakPtr(), annotation),
        annotation);
    if (rv == ERR_IO_PENDING) {
      return rv;
    }
    if (rv <= 0) {
      framed_write_buf_.reset();
      framing_error_ = rv == 0 ? ERR_CONNECTION_CLOSED : rv;
      return framing_error_;
    }
    framed_write_buf_->DidConsume(rv);
    if (!framed_write_buf_->BytesRemaining()) {
      framed_write_buf_.reset();
    }
  }
  return framing_error_ ? framing_error_ : ERR_CONNECTION_CLOSED;
}

void LeafClientSocket::OnFramedWrite(NetworkTrafficAnnotationTag annotation,
                                     int result) {
  if (result <= 0) {
    framed_write_buf_.reset();
    framing_error_ = result == 0 ? ERR_CONNECTION_CLOSED : result;
    std::move(framed_write_callback_).Run(framing_error_);
    return;
  }
  framed_write_buf_->DidConsume(result);
  if (!framed_write_buf_->BytesRemaining()) {
    framed_write_buf_.reset();
  }
  const int rv = FlushFramedWrites(annotation);
  if (rv != ERR_IO_PENDING) {
    std::move(framed_write_callback_).Run(rv == OK ? framed_write_length_ : rv);
  }
}

int LeafClientSocket::SetReceiveBufferSize(int32_t size) {
  if (!transport_socket_) {
    return ERR_UNEXPECTED;
  }
  return transport_socket_->SetReceiveBufferSize(size);
}

int LeafClientSocket::SetSendBufferSize(int32_t size) {
  if (!transport_socket_) {
    return ERR_UNEXPECTED;
  }
  return transport_socket_->SetSendBufferSize(size);
}

int LeafClientSocket::GetPeerAddress(IPEndPoint* address) const {
  if (!transport_socket_) {
    return ERR_UNEXPECTED;
  }
  return transport_socket_->GetPeerAddress(address);
}

int LeafClientSocket::GetLocalAddress(IPEndPoint* address) const {
  if (!transport_socket_) {
    return ERR_UNEXPECTED;
  }
  return transport_socket_->GetLocalAddress(address);
}

}  // namespace net
