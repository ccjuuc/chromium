// Copyright 2026 The Xenon Overlay Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "xenon_overlay/chrome/browser/ui/webui/xenon_proxy_probe.h"

#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/numerics/safe_conversions.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/network_service_instance.h"
#include "net/base/load_flags.h"
#include "net/base/net_errors.h"
#include "net/base/proxy_server.h"
#include "net/http/http_auth_preferences.h"
#include "net/http/http_response_headers.h"
#include "net/http/http_status_code.h"
#include "net/proxy_resolution/proxy_config.h"
#include "net/proxy_resolution/proxy_config_with_annotation.h"
#include "net/traffic_annotation/network_traffic_annotation.h"
#include "services/cert_verifier/public/mojom/cert_verifier_service_factory.mojom.h"
#include "services/network/public/cpp/originating_process_id.h"
#include "services/network/public/cpp/resource_request.h"
#include "services/network/public/cpp/simple_url_loader.h"
#include "services/network/public/mojom/url_response_head.mojom.h"
#include "url/gurl.h"

namespace xenon {

namespace {

constexpr base::TimeDelta kProbeTimeout = base::Seconds(12);

constexpr net::NetworkTrafficAnnotationTag kProbeTrafficAnnotation =
    net::DefineNetworkTrafficAnnotation("xenon_leaf_connectivity_probe", R"(
      semantics {
        sender: "Xenon Proxy Settings"
        description:
          "Checks connectivity through a user-selected proxy using a "
          "fixed public HTTPS endpoint."
        trigger: "The user selects Test Connection in the proxy settings."
        data:
          "The selected proxy receives its protocol-specific authentication. "
          "The HTTPS probe contains no personal data or cookies."
        destination: OTHER
        destination_other: "The selected proxy and https://example.com/."
      }
      policy {
        cookies_allowed: NO
        setting: "The check only runs when invoked in Xenon proxy settings."
        policy_exception_justification: "User-initiated connectivity check."
      })");

}  // namespace

XenonProxyProbe::XenonProxyProbe() = default;
XenonProxyProbe::~XenonProxyProbe() = default;

void XenonProxyProbe::Start(const net::ProxyServer& server, Callback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  CHECK(start_time_.is_null());
  CHECK(server.is_leaf_outbound());
  DCHECK(callback);
  start_time_ = base::TimeTicks::Now();
  callback_ = std::move(callback);
  // Response metadata deliberately omits the credential and URI parameters.
  proxy_chain_ = net::ProxyChain(server.scheme(), server.host_port_pair());

  // Pin the isolated context to a single proxy, with no configuration client
  // and no direct fallback.
  net::ProxyConfig config;
  auto& rules = config.proxy_rules();
  rules.type = net::ProxyConfig::ProxyRules::Type::PROXY_LIST;
  rules.single_proxies.AddProxyChain(net::ProxyChain(server));
  auto params = network::mojom::NetworkContextParams::New();
  params->initial_proxy_config =
      net::ProxyConfigWithAnnotation(config, kProbeTrafficAnnotation);
  params->cert_verifier_params = content::GetCertVerifierParams(
      cert_verifier::mojom::CertVerifierCreationParams::New());
  params->http_cache_enabled = false;
  params->enable_referrers = false;
  params->http_auth_static_network_context_params =
      network::mojom::HttpAuthStaticNetworkContextParams::New();
  params->http_auth_static_network_context_params->allow_default_credentials =
      net::HttpAuthPreferences::DISALLOW_DEFAULT_CREDENTIALS;
  content::CreateNetworkContextInNetworkService(
      context_.BindNewPipeAndPassReceiver(), std::move(params));
  context_.set_disconnect_handler(base::BindOnce(
      &XenonProxyProbe::OnNetworkDisconnected, weak_factory_.GetWeakPtr()));

  auto factory_params = network::mojom::URLLoaderFactoryParams::New();
  factory_params->process_id = network::OriginatingProcessId::browser();
  factory_params->automatically_assign_isolation_info = true;
  context_->CreateURLLoaderFactory(factory_.BindNewPipeAndPassReceiver(),
                                   std::move(factory_params));

  auto request = std::make_unique<network::ResourceRequest>();
  request->url = GURL("https://example.com/");
  request->method = "GET";
  request->credentials_mode = network::mojom::CredentialsMode::kOmit;
  request->redirect_mode = network::mojom::RedirectMode::kError;
  request->do_not_prompt_for_login = true;
  // kOmit already blocks sending and saving cookies. The URL loader factory
  // rejects the network-service-only LOAD_DO_NOT_SAVE_COOKIES flag.
  request->load_flags = net::LOAD_DISABLE_CACHE;
  loader_ = network::SimpleURLLoader::Create(std::move(request),
                                             kProbeTrafficAnnotation);
  loader_->SetTimeoutDuration(kProbeTimeout);
  loader_->DownloadHeadersOnly(
      factory_.get(),
      base::BindOnce(&XenonProxyProbe::OnResponse, weak_factory_.GetWeakPtr()));
}

void XenonProxyProbe::OnResponse(
    scoped_refptr<net::HttpResponseHeaders> headers) {
  const int net_error = loader_->NetError();
  const network::mojom::URLResponseHead* response = loader_->ResponseInfo();
  if (net_error == net::OK && headers &&
      headers->response_code() == net::HTTP_OK && response &&
      response->proxy_chain == proxy_chain_) {
    Finish({});
    return;
  }
  Finish(net_error == net::ERR_TIMED_OUT ? "连接测试超时" : "连接测试失败");
}

void XenonProxyProbe::OnNetworkDisconnected() {
  Finish("连接测试失败");
}

void XenonProxyProbe::Finish(std::string error) {
  weak_factory_.InvalidateWeakPtrs();
  loader_.reset();
  factory_.reset();
  context_.reset();
  const bool ok = error.empty();
  const int elapsed = base::saturated_cast<int>(
      (base::TimeTicks::Now() - start_time_).InMilliseconds());
  std::move(callback_).Run(ok, elapsed, std::move(error));
}

}  // namespace xenon
