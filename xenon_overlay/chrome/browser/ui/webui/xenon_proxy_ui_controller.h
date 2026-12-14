// Copyright 2026 The Xenon Overlay Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef XENON_OVERLAY_CHROME_BROWSER_UI_WEBUI_XENON_PROXY_UI_CONTROLLER_H_
#define XENON_OVERLAY_CHROME_BROWSER_UI_WEBUI_XENON_PROXY_UI_CONTROLLER_H_

#include "content/public/browser/web_ui_controller.h"
#include "content/public/browser/webui_config.h"

namespace xenon {

class XenonProxyUIController final : public content::WebUIController {
 public:
  explicit XenonProxyUIController(content::WebUI* web_ui);
};

class XenonProxyConfig final
    : public content::DefaultWebUIConfig<XenonProxyUIController> {
 public:
  XenonProxyConfig();
  bool IsWebUIEnabled(content::BrowserContext* context) override;
};

}  // namespace xenon

#endif  // XENON_OVERLAY_CHROME_BROWSER_UI_WEBUI_XENON_PROXY_UI_CONTROLLER_H_
