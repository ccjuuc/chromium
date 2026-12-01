// Copyright 2026 The Xenon Overlay Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "xenon_overlay/chrome/browser/ipc/xenon_electron_devtools_target.h"

#include <utility>

#include "content/public/browser/browser_context.h"

namespace xenon::ipc {

ElectronDevToolsTarget::ElectronDevToolsTarget(
    content::WebContents* contents,
    std::string app_name,
    content::BrowserContext* host_context)
    : WebContentsUserData(*contents),
      app_name_(std::move(app_name)),
      host_context_(host_context ? host_context->GetWeakPtr() : nullptr) {}

ElectronDevToolsTarget::~ElectronDevToolsTarget() = default;

WEB_CONTENTS_USER_DATA_KEY_IMPL(ElectronDevToolsTarget);

}  // namespace xenon::ipc
