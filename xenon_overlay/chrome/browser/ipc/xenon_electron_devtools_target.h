// Copyright 2026 The Xenon Overlay Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef XENON_OVERLAY_CHROME_BROWSER_IPC_XENON_ELECTRON_DEVTOOLS_TARGET_H_
#define XENON_OVERLAY_CHROME_BROWSER_IPC_XENON_ELECTRON_DEVTOOLS_TARGET_H_

#include <string>

#include "base/memory/weak_ptr.h"
#include "content/public/browser/web_contents_user_data.h"

namespace content {
class BrowserContext;
}

namespace xenon::ipc {

inline constexpr char kElectronMainDevToolsIdPrefix[] = "xenon-electron-main-";

class ElectronDevToolsTarget
    : public content::WebContentsUserData<ElectronDevToolsTarget> {
 public:
  ~ElectronDevToolsTarget() override;

  const std::string& app_name() const { return app_name_; }
  content::BrowserContext* host_context() const { return host_context_.get(); }

 private:
  friend class content::WebContentsUserData<ElectronDevToolsTarget>;

  ElectronDevToolsTarget(content::WebContents* contents,
                         std::string app_name,
                         content::BrowserContext* host_context);

  const std::string app_name_;
  const base::WeakPtr<content::BrowserContext> host_context_;

  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

}  // namespace xenon::ipc

#endif  // XENON_OVERLAY_CHROME_BROWSER_IPC_XENON_ELECTRON_DEVTOOLS_TARGET_H_
