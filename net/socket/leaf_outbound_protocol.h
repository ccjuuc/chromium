// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef NET_SOCKET_LEAF_OUTBOUND_PROTOCOL_H_
#define NET_SOCKET_LEAF_OUTBOUND_PROTOCOL_H_

namespace net {

// Proxy protocols handled by LeafConnectJob.
enum class LeafOutboundProtocol {
  kVless,
  kVmess,
  kTrojan,
  kAnyTls,
};

}  // namespace net

#endif  // NET_SOCKET_LEAF_OUTBOUND_PROTOCOL_H_
