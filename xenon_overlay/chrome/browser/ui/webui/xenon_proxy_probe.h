// Copyright 2026 The Xenon Overlay Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef XENON_OVERLAY_CHROME_BROWSER_UI_WEBUI_XENON_PROXY_PROBE_H_
#define XENON_OVERLAY_CHROME_BROWSER_UI_WEBUI_XENON_PROXY_PROBE_H_

#include <memory>
#include <string>

#include "base/functional/callback.h"
#include "base/memory/scoped_refptr.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "net/base/proxy_chain.h"
#include "services/network/public/mojom/network_context.mojom.h"
#include "services/network/public/mojom/url_loader_factory.mojom.h"

namespace net {
class HttpResponseHeaders;
class ProxyServer;
}  // namespace net

namespace network {
class SimpleURLLoader;
}  // namespace network

namespace xenon {

// Runs one connectivity check on the UI sequence. Destruction cancels it.
class XenonProxyProbe {
 public:
  using Callback = base::OnceCallback<void(bool, int, std::string)>;

  XenonProxyProbe();
  ~XenonProxyProbe();

  XenonProxyProbe(const XenonProxyProbe&) = delete;
  XenonProxyProbe& operator=(const XenonProxyProbe&) = delete;

  void Start(const net::ProxyServer& server, Callback callback);

 private:
  void OnResponse(scoped_refptr<net::HttpResponseHeaders> headers);
  void OnNetworkDisconnected();
  void Finish(std::string error);

  base::TimeTicks start_time_;
  net::ProxyChain proxy_chain_;
  Callback callback_;
  mojo::Remote<network::mojom::NetworkContext> context_;
  mojo::Remote<network::mojom::URLLoaderFactory> factory_;
  std::unique_ptr<network::SimpleURLLoader> loader_;
  base::WeakPtrFactory<XenonProxyProbe> weak_factory_{this};
};

}  // namespace xenon

#endif  // XENON_OVERLAY_CHROME_BROWSER_UI_WEBUI_XENON_PROXY_PROBE_H_
