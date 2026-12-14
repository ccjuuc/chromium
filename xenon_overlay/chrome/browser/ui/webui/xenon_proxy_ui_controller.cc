// Copyright 2026 The Xenon Overlay Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "xenon_overlay/chrome/browser/ui/webui/xenon_proxy_ui_controller.h"

#include "net/net_buildflags.h"

#if BUILDFLAG(ENABLE_CHROMIUM_LEAF) && \
    BUILDFLAG(CHROMIUM_LEAF_BUILTIN_DEFAULT_PROXY)

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/memory/weak_ptr.h"
#include "base/path_service.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/task/thread_pool.h"
#include "base/values.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/common/chrome_paths.h"
#include "components/prefs/pref_service.h"
#include "components/proxy_config/proxy_config_dictionary.h"
#include "components/proxy_config/proxy_config_pref_names.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_ui.h"
#include "content/public/browser/web_ui_data_source.h"
#include "content/public/browser/web_ui_message_handler.h"
#include "content/public/common/url_constants.h"
#include "net/base/proxy_server.h"
#include "net/base/proxy_string_util.h"
#include "xenon_overlay/chrome/browser/ui/webui/xenon_proxy_probe.h"
#include "xenon_overlay/resources/grit/xenon_resources.h"

namespace xenon {
namespace {

constexpr char kHost[] = "xenon-proxy";
constexpr char kNodeName[] = "chromium_leaf.node_name";
constexpr char kLeafUri[] = "chromium_leaf.vless_uri";
constexpr char kPatterns[] = "chromium_leaf.proxy_host_patterns";
constexpr int kBuiltin = -1;
constexpr int kOther = -2;
constexpr size_t kMaxProbes = 3;

struct Node {
  std::string name;
  std::string uri;
  net::ProxyServer server;
  bool insecure;
  int passed;
  std::string tested_on;

  const char* Protocol() const {
    if (server.is_vless()) {
      return "VLESS";
    }
    if (server.is_vmess()) {
      return "VMess";
    }
    return server.is_trojan() ? "Trojan" : "AnyTLS";
  }

  std::string Transport() const {
    const auto& query = server.leaf_uri_query();
    std::string result = base::EqualsCaseInsensitiveASCII(
                             net::LeafUriQueryLookup(query, "type"), "ws")
                             ? "WS"
                             : "TCP";
    if (server.is_anytls() || net::LeafOutboundQueryUsesTransportTls(query)) {
      result += " + TLS";
    }
    return result;
  }
};

// Imported connection parameters stay in the browser process. A missing
// catalog is normal before the first import, a broken one is an error.
std::optional<std::vector<Node>> LoadNodes() {
  base::FilePath dir;
  std::string data;
  if (!base::PathService::Get(chrome::DIR_USER_DATA, &dir)) {
    return std::nullopt;
  }
  const auto path = dir.AppendASCII("Xenon Proxy Nodes.json");
  if (!base::PathExists(path)) {
    return std::vector<Node>();
  }
  if (!base::ReadFileToStringWithMaxSize(path, &data, 1024 * 1024)) {
    return std::nullopt;
  }
  const auto config = base::JSONReader::ReadDict(data, base::JSON_PARSE_RFC);
  const auto* list = config ? config->FindList("nodes") : nullptr;
  if (!list || list->size() > 512) {
    return std::nullopt;
  }
  std::vector<Node> result;
  for (const auto& item : *list) {
    const auto* dict = item.GetIfDict();
    const auto* name = dict ? dict->FindString("name") : nullptr;
    const auto* uri = dict ? dict->FindString("uri") : nullptr;
    if (!name || name->empty() || name->find("://") != std::string::npos ||
        name->find_first_of("\t\r\n") != std::string::npos || !uri ||
        uri->find_first_of(";,\t\r\n ") != std::string::npos) {
      continue;
    }
    auto server =
        net::ProxyUriToProxyServer(*uri, net::ProxyServer::SCHEME_INVALID);
    if (!server.is_anytls()) {
      continue;
    }
    auto options = net::ParseAnyTlsProxyOptions(server.leaf_uri_query());
    if (!options) {
      continue;
    }
    const int passed = dict->FindInt("passed").value_or(-1);
    const auto* date = dict->FindString("testedOn");
    result.push_back({*name, *uri, std::move(server),
                      options->skip_certificate_verification,
                      passed >= 0 && passed <= 2 ? passed : -1,
                      date && date->size() <= 20 ? *date : ""});
  }
  if (result.empty() && !list->empty()) {
    return std::nullopt;
  }
  return result;
}

std::optional<std::string> NormalizePatterns(std::string_view value) {
  if (value.size() > 4096) {
    return std::nullopt;
  }
  value = base::TrimWhitespaceASCII(value, base::TRIM_ALL);
  if (value.empty()) {
    return std::string();
  }
  if (value == "*") {
    return "*";
  }
  auto domains = base::SplitString(value, ",;\n", base::TRIM_WHITESPACE,
                                    base::SPLIT_WANT_NONEMPTY);
  if (domains.empty()) {
    return std::nullopt;
  }
  for (auto& pattern : domains) {
    pattern = base::ToLowerASCII(pattern);
    std::string_view host = pattern;
    if (host.starts_with("*.")) {
      host.remove_prefix(2);
    }
    if (host.empty() || host.size() > 253) {
      return std::nullopt;
    }
    for (auto label : base::SplitStringPiece(
             host, ".", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL)) {
      if (label.empty() || label.size() > 63 || label.front() == '-' ||
          label.back() == '-' || !std::ranges::all_of(label, [](char c) {
            return base::IsAsciiAlpha(c) || base::IsAsciiDigit(c) || c == '-';
          })) {
        return std::nullopt;
      }
    }
  }
  return base::JoinString(domains, ",");
}

class ProxyHandler final : public content::WebUIMessageHandler {
 public:
  void RegisterMessages() override {
    web_ui()->RegisterMessageCallback(
        "getProxyState", base::BindRepeating(&ProxyHandler::Load,
                                             base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "selectProxyNode", base::BindRepeating(&ProxyHandler::Select,
                                               base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "setProxyPatterns", base::BindRepeating(&ProxyHandler::SetPatterns,
                                                base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "probeProxyNode", base::BindRepeating(&ProxyHandler::Probe,
                                              base::Unretained(this)));
  }

  void OnJavascriptDisallowed() override {
    weak_factory_.InvalidateWeakPtrs();
    probes_.clear();
    nodes_.clear();
    loading_ = false;
  }

 private:
  PrefService* prefs() {
    return Profile::FromWebUI(web_ui())->GetPrefs();
  }

  // Migrate legacy profiles where setting a dotted preference created a
  // partial proxy dictionary without the fixed servers mode.
  std::optional<base::DictValue> WritableConfig() {
    using namespace proxy_config::prefs;
    if (!prefs()->IsUserModifiablePreference(kProxy) ||
        !prefs()->IsUserModifiablePreference(kChromiumLeafVlessUri) ||
        !prefs()->IsUserModifiablePreference(kChromiumLeafProxyHostPatterns)) {
      return std::nullopt;
    }
    auto config = prefs()->GetDict(kProxy).Clone();
    if (!config.Find("mode")) {
      auto defaults = prefs()->GetDefaultPrefValue(kProxy)->GetDict().Clone();
      defaults.Merge(std::move(config));
      config = std::move(defaults);
    }
    ProxyConfigDictionary dictionary(config.Clone());
    ProxyPrefs::ProxyMode mode;
    std::string server;
    if (!dictionary.GetMode(&mode) || mode != ProxyPrefs::MODE_FIXED_SERVERS ||
        !dictionary.GetProxyServer(&server) ||
        !net::ProxyUriToProxyServer(server, net::ProxyServer::SCHEME_INVALID)
             .is_leaf_outbound()) {
      return std::nullopt;
    }
    // A conventional bypass list excludes hosts. It must never be displayed
    // or edited as an allowlist by this split-routing UI.
    const auto* scope = config.FindStringByDottedPath(kPatterns);
    if (!config.FindBool("reverse_bypass").value_or(false) &&
        (!scope || scope->empty())) {
      return std::nullopt;
    }
    return config;
  }

  void Respond(const std::string& callback) {
    auto config = WritableConfig();
    int active = kOther;
    std::string patterns;
    if (config) {
      const auto* uri = config->FindStringByDottedPath(kLeafUri);
      if (!uri || uri->empty()) {
        uri = config->FindString("server");
      }
      const auto* name = config->FindStringByDottedPath(kNodeName);
      if (uri && *uri == net::kChromiumLeafDefaultProxyUri) {
        active = kBuiltin;
      } else if (uri) {
        for (const auto& [id, node] : nodes_) {
          if (node.uri == *uri && (active == kOther ||
                                   (name && *name == node.name))) {
            active = id;
          }
        }
      }
      const auto* scope = config->FindStringByDottedPath(kPatterns);
      if (!scope || scope->empty()) {
        scope = config->FindString("bypass_list");
      }
      if (scope) {
        patterns = *scope;
      }
    }
    base::ListValue list;
    for (const auto& [id, node] : nodes_) {
      list.Append(base::DictValue()
                      .Set("id", id)
                      .Set("name", node.name)
                      .Set("protocol", node.Protocol())
                      .Set("transport", node.Transport())
                      .Set("builtin", id < 0)
                      .Set("insecure", node.insecure)
                      .Set("passed", node.passed)
                      .Set("testedOn", node.tested_on));
    }
    base::DictValue state;
    state.Set("nodes", std::move(list));
    state.Set("patterns", patterns);
    state.Set("activeId", active);
    state.Set("editable", config.has_value());
    state.Set("catalogError", catalog_error_);
    state.Set("error", nodes_.empty() ? "未读取到可用的代理配置。" : "");
    ResolveJavascriptCallback(callback, state);
  }

  bool Check(const base::ListValue& args, size_t count) {
    if (args.empty() || !args[0].is_string()) {
      return false;
    }
    AllowJavascript();
    if (loading_ || args.size() != count) {
      RejectJavascriptCallback(args[0], "请刷新后重试。");
      return false;
    }
    return true;
  }

  void Load(const base::ListValue& args) {
    if (!Check(args, 1)) {
      return;
    }
    if (!probes_.empty()) {
      RejectJavascriptCallback(args[0], "请等待节点测试结束。");
      return;
    }
    loading_ = true;
    base::ThreadPool::PostTaskAndReplyWithResult(
        FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_VISIBLE},
        base::BindOnce(&LoadNodes),
        base::BindOnce(&ProxyHandler::Loaded, weak_factory_.GetWeakPtr(),
                       args[0].GetString()));
  }

  void Loaded(const std::string& callback,
              std::optional<std::vector<Node>> nodes) {
    loading_ = false;
    catalog_error_ = !nodes;
    nodes_.clear();
    // The first bundled configuration is also the restore target. Reserve
    // kOther for an active URI that no longer appears in either catalog.
    const auto builtins = net::ChromiumLeafDefaultProxyUris();
    for (size_t index = 0; index < builtins.size(); ++index) {
      const char* uri = builtins[index];
      auto server =
          net::ProxyUriToProxyServer(uri, net::ProxyServer::SCHEME_INVALID);
      if (!server.is_leaf_outbound()) {
        continue;
      }
      const int id = index == 0 ? kBuiltin : kOther - static_cast<int>(index);
      Node node{"", uri, std::move(server), false, -1, ""};
      node.name = std::string("内置 ") + node.Protocol();
      nodes_.emplace(id, std::move(node));
    }
    if (nodes) {
      for (auto& node : *nodes) {
        nodes_.emplace(next_id_++, std::move(node));
      }
    }
    Respond(callback);
  }

  void Select(const base::ListValue& args) {
    if (!Check(args, 2)) {
      return;
    }
    auto config = WritableConfig();
    const int id = args[1].GetIfInt().value_or(kOther);
    const auto it = nodes_.find(id);
    if (!config || it == nodes_.end()) {
      RejectJavascriptCallback(args[0], "此节点不可用或代理设置受管理。");
      return;
    }
    if (id < 0) {
      config->RemoveByDottedPath(kNodeName);
    } else {
      config->SetByDottedPath(kNodeName, it->second.name);
    }
    config->SetByDottedPath(kLeafUri, it->second.uri);
    // Write the complete dictionary atomically so the proxy tracker sees
    // the new server and the existing routing rules in one notification.
    prefs()->SetDict(proxy_config::prefs::kProxy, std::move(*config));
    Respond(args[0].GetString());
  }

  void SetPatterns(const base::ListValue& args) {
    if (!Check(args, 2)) {
      return;
    }
    auto config = WritableConfig();
    const auto* text = args[1].GetIfString();
    auto normalized = text ? NormalizePatterns(*text) : std::nullopt;
    if (!config || !normalized) {
      RejectJavascriptCallback(args[0], "无法保存，请检查域名格式和代理权限。");
      return;
    }
    config->SetByDottedPath(kPatterns, *normalized);
    config->Set("bypass_list", *normalized);
    config->Set("reverse_bypass", true);
    prefs()->SetDict(proxy_config::prefs::kProxy, std::move(*config));
    Respond(args[0].GetString());
  }

  void Probe(const base::ListValue& args) {
    if (!Check(args, 2)) {
      return;
    }
    const int id = args[1].GetIfInt().value_or(kOther);
    const auto it = nodes_.find(id);
    if (it == nodes_.end() || !WritableConfig() ||
        probes_.size() >= kMaxProbes || probes_.contains(id)) {
      RejectJavascriptCallback(args[0], "无法启动测试。");
      return;
    }
    auto& probe = probes_[id];
    probe = std::make_unique<XenonProxyProbe>();
    probe->Start(it->second.server,
                 base::BindOnce(&ProxyHandler::ProbeDone,
                                weak_factory_.GetWeakPtr(), id,
                                args[0].GetString()));
  }

  void ProbeDone(int id, const std::string& callback, bool ok, int ms,
                 std::string error) {
    probes_.erase(id);
    base::DictValue result;
    result.Set("ok", ok);
    result.Set("ms", ms);
    result.Set("error", std::move(error));
    ResolveJavascriptCallback(callback, result);
  }

  bool loading_ = false;
  bool catalog_error_ = false;
  int next_id_ = 0;
  std::map<int, Node> nodes_;
  std::map<int, std::unique_ptr<XenonProxyProbe>> probes_;
  base::WeakPtrFactory<ProxyHandler> weak_factory_{this};
};

}  // namespace

XenonProxyConfig::XenonProxyConfig()
    : DefaultWebUIConfig(content::kChromeUIScheme, kHost) {}

bool XenonProxyConfig::IsWebUIEnabled(content::BrowserContext* context) {
  return Profile::FromBrowserContext(context)->IsRegularProfile();
}

XenonProxyUIController::XenonProxyUIController(content::WebUI* web_ui)
    : content::WebUIController(web_ui) {
  auto* source = content::WebUIDataSource::CreateAndAdd(
      web_ui->GetWebContents()->GetBrowserContext(), kHost);
  source->AddResourcePath("index.css", IDR_XENON_PROXY_CSS);
  source->AddResourcePath("index.js", IDR_XENON_PROXY_JS);
  source->SetDefaultResource(IDR_XENON_PROXY_HTML);
  web_ui->AddMessageHandler(std::make_unique<ProxyHandler>());
}

}  // namespace xenon

#endif  // BUILDFLAG(ENABLE_CHROMIUM_LEAF) && BUILDFLAG(CHROMIUM_LEAF_BUILTIN_DEFAULT_PROXY)
