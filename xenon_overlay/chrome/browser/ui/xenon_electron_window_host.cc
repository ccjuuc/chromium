// Copyright 2026 The Xenon Overlay Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "xenon_overlay/chrome/browser/ui/xenon_electron_window_host.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "base/auto_reset.h"
#include "base/check_op.h"
#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/memory/weak_ptr.h"
#include "base/numerics/clamped_math.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/sequenced_task_runner.h"
#include "base/values.h"
#include "build/build_config.h"
#include "chrome/browser/lifetime/browser_shutdown.h"
#include "components/embedder_support/user_agent_utils.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/navigation_entry.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/render_process_host.h"
#include "content/public/browser/render_widget_host.h"
#include "content/public/browser/site_instance.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/web_contents_visibility_policy.h"
#include "content/public/common/color_parser.h"
#include "net/base/net_errors.h"
#include "third_party/blink/public/common/user_agent/user_agent_metadata.h"
#include "third_party/blink/public/common/web_preferences/web_preferences.h"
#include "xenon_overlay/chrome/browser/ipc/xenon_electron_zoom.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "ui/base/models/image_model.h"
#include "ui/base/mojom/menu_source_type.mojom.h"
#include "ui/base/page_transition_types.h"
#include "ui/compositor/compositor.h"
#include "ui/display/display.h"
#include "ui/display/screen.h"
#include "ui/events/event_constants.h"
#include "ui/gfx/codec/png_codec.h"
#include "ui/gfx/geometry/point.h"
#include "ui/gfx/geometry/rect.h"
#include "ui/gfx/geometry/size.h"
#include "ui/gfx/image/image_skia.h"
#include "ui/gfx/native_ui_types.h"
#include "ui/menus/simple_menu_model.h"
#include "ui/views/controls/menu/menu_runner.h"
#include "ui/views/controls/webview/web_dialog_view.h"
#include "ui/views/widget/widget.h"
#include "url/gurl.h"
#include "xenon_overlay/buildflags/buildflags.h"
#include "xenon_overlay/chrome/browser/ipc/xenon_electron_guest.h"
#include "xenon_overlay/chrome/browser/ipc/xenon_electron_document_registration.h"
#include "xenon_overlay/chrome/browser/ipc/xenon_electron_navigation.h"
#include "xenon_overlay/chrome/browser/ipc/xenon_electron_session_bridge.h"
#include "xenon_overlay/chrome/browser/ui/xenon_electron_keyboard.h"
#include "xenon_overlay/chrome/browser/ui/xenon_menu_runner.h"
#include "xenon_overlay/chrome/browser/ui/xenon_web_dialog.h"
#include "xenon_overlay/chrome/browser/xenon_manager.h"

#if BUILDFLAG(IS_MAC)
#include "xenon_overlay/chrome/browser/ui/xenon_electron_window_mac.h"
#include "xenon_overlay/chrome/browser/ui/xenon_mac_player_host.h"
#endif

#if BUILDFLAG(IS_WIN)
#include <windows.h>

#include <commctrl.h>
#include <dwmapi.h>

#include "base/win/windows_version.h"
#include "ui/base/win/shell.h"
#include "ui/display/win/screen_win.h"
#include "ui/gfx/win/rendering_window_manager.h"
#include "ui/views/win/hwnd_util.h"
#endif

namespace xenon {
namespace {

std::optional<int> FindInteger(const base::DictValue& dict,
                               const std::string& key) {
  const base::Value* value = dict.Find(key);
  if (!value) {
    return std::nullopt;
  }
  if (value->is_int()) {
    return value->GetInt();
  }
  if (value->is_double() && std::isfinite(value->GetDouble())) {
    return static_cast<int>(std::lround(value->GetDouble()));
  }
  return std::nullopt;
}

base::Value BoundsToValue(const gfx::Rect& bounds) {
  base::DictValue value;
  value.Set("x", bounds.x());
  value.Set("y", bounds.y());
  value.Set("width", bounds.width());
  value.Set("height", bounds.height());
  return base::Value(std::move(value));
}

base::Value SizeToValue(const gfx::Size& size) {
  base::DictValue value;
  value.Set("width", size.width());
  value.Set("height", size.height());
  return base::Value(std::move(value));
}

base::Value DisplayToValue(const display::Display& display) {
  base::DictValue value;
  value.Set("id", static_cast<double>(display.id()));
  value.Set("bounds", BoundsToValue(display.bounds()));
  value.Set("workArea", BoundsToValue(display.work_area()));
  value.Set("size", SizeToValue(display.size()));
  value.Set("workAreaSize", SizeToValue(display.work_area_size()));
  value.Set("scaleFactor", display.device_scale_factor());
  value.Set("rotation", display.RotationAsDegree());
  value.Set("internal", display.IsInternal());
  value.Set("label", display.label());
  value.Set("colorDepth", display.color_depth());
  value.Set("depthPerComponent", display.depth_per_component());
  value.Set("monochrome", display.is_monochrome());
  value.Set("displayFrequency", display.display_frequency());
  return base::Value(std::move(value));
}

std::optional<int> FindScreenCoordinate(const base::DictValue& dict,
                                        const std::string& key) {
  const base::Value* value = dict.Find(key);
  if (!value || (!value->is_int() && !value->is_double())) {
    return std::nullopt;
  }
  const double number = value->GetDouble();
  if (!std::isfinite(number) || std::trunc(number) != number ||
      number < std::numeric_limits<int>::min() ||
      number > std::numeric_limits<int>::max()) {
    return std::nullopt;
  }
  return static_cast<int>(number);
}

bool CallElectronScreen(const base::Value& arguments,
                        base::Value* result,
                        std::string* error) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  *result = base::Value();
  error->clear();
  const base::DictValue* options = arguments.GetIfDict();
  const std::string* method = options ? options->FindString("method") : nullptr;
  if (!method) {
    *error = "screen call requires a method";
    return false;
  }
  display::Screen* screen = display::Screen::Get();
  if (!screen) {
    *error = "screen is unavailable";
    return false;
  }
  if (*method == "getCursorScreenPoint") {
    const gfx::Point point = screen->GetCursorScreenPoint();
    base::DictValue value;
    value.Set("x", point.x());
    value.Set("y", point.y());
    *result = base::Value(std::move(value));
    return true;
  }
  if (*method == "getAllDisplays") {
    base::ListValue displays;
    for (const auto& display : screen->GetAllDisplays()) {
      displays.Append(DisplayToValue(display));
    }
    *result = base::Value(std::move(displays));
    return true;
  }

  display::Display display;
  if (*method == "getPrimaryDisplay") {
    display = screen->GetPrimaryDisplay();
  } else if (*method == "getDisplayMatching") {
    const base::DictValue* rect = options->FindDict("rect");
    const auto x = rect ? FindScreenCoordinate(*rect, "x") : std::nullopt;
    const auto y = rect ? FindScreenCoordinate(*rect, "y") : std::nullopt;
    const auto width =
        rect ? FindScreenCoordinate(*rect, "width") : std::nullopt;
    const auto height =
        rect ? FindScreenCoordinate(*rect, "height") : std::nullopt;
    if (!x || !y || !width || !height || *width < 0 || *height < 0 ||
        static_cast<int64_t>(*x) + *width > std::numeric_limits<int>::max() ||
        static_cast<int64_t>(*y) + *height > std::numeric_limits<int>::max()) {
      *error = "screen.getDisplayMatching requires a valid integer rectangle";
      return false;
    }
    display = screen->GetDisplayMatching(gfx::Rect(*x, *y, *width, *height));
  } else if (*method == "getDisplayNearestPoint") {
    const base::DictValue* point = options->FindDict("point");
    const auto x = point ? FindScreenCoordinate(*point, "x") : std::nullopt;
    const auto y = point ? FindScreenCoordinate(*point, "y") : std::nullopt;
    if (!x || !y) {
      *error = "screen.getDisplayNearestPoint requires a valid integer point";
      return false;
    }
    display = screen->GetDisplayNearestPoint(gfx::Point(*x, *y));
  } else {
    *error = "Unsupported screen method: " + *method;
    return false;
  }
  if (!display.is_valid()) {
    *error = "screen display is unavailable";
    return false;
  }
  *result = DisplayToValue(display);
  return true;
}

#if BUILDFLAG(IS_WIN)
constexpr UINT_PTR kElectronWindowSubclassId = 0x58454e4f;  // "XENO"

void ConfigureFramelessDwmWindow(HWND hwnd, bool round_corners) {
  if (!hwnd || base::win::GetVersion() < base::win::Version::WIN11) {
    return;
  }
  // A top-level transparent BrowserWindow is an unconstrained layered canvas;
  // applying the system rounded clip would incorrectly trim its contents.
  // Owned overlays may opt into the native parent's rounded outer clip.
  DWM_WINDOW_CORNER_PREFERENCE corner_preference =
      round_corners ? DWMWCP_ROUND : DWMWCP_DONOTROUND;
  ::DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE,
                          &corner_preference, sizeof(corner_preference));

  // DWMWA_BORDER_COLOR is intentionally numeric so the code also builds with
  // Windows SDKs predating the named constant.
  constexpr DWORD kDwmwaBorderColor = 34;
  constexpr COLORREF kDwmColorNone = 0xFFFFFFFE;
  COLORREF border_color = kDwmColorNone;
  ::DwmSetWindowAttribute(hwnd, kDwmwaBorderColor, &border_color,
                          sizeof(border_color));
}

bool CanResetDwmAppearance(uint32_t message) {
  return message == WM_SHOWWINDOW || message == WM_NCACTIVATE ||
         message == WM_THEMECHANGED ||
         message == WM_DWMCOLORIZATIONCOLORCHANGED ||
         message == WM_SETTINGCHANGE || message == WM_STYLECHANGED;
}

gfx::Rect GetVisibleWindowBoundsInScreen(views::Widget* widget) {
  if (!widget) {
    return gfx::Rect();
  }
  const gfx::Rect window_bounds = widget->GetWindowBoundsInScreen();
  HWND hwnd = views::HWNDForWidget(widget);
  RECT visible_bounds = {};
  if (!hwnd || FAILED(::DwmGetWindowAttribute(
                   hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &visible_bounds,
                   sizeof(visible_bounds))) ||
      visible_bounds.right <= visible_bounds.left ||
      visible_bounds.bottom <= visible_bounds.top) {
    return window_bounds;
  }
  return display::win::GetScreenWin()->ScreenToDIPRect(
      hwnd, gfx::Rect(visible_bounds.left, visible_bounds.top,
                      visible_bounds.right - visible_bounds.left,
                      visible_bounds.bottom - visible_bounds.top));
}

void SetVisibleWindowBounds(views::Widget* widget,
                            const gfx::Rect& visible_bounds) {
  if (!widget || visible_bounds.IsEmpty()) {
    return;
  }
  gfx::Rect window_bounds = widget->GetWindowBoundsInScreen();
  const gfx::Rect current_visible_bounds =
      GetVisibleWindowBoundsInScreen(widget);
  if (current_visible_bounds == visible_bounds) {
    return;
  }

  // GetWindowRect includes the invisible resize frame while
  // DWMWA_EXTENDED_FRAME_BOUNDS does not. Preserve those per-window insets so
  // windows with different opacity/style still share one visible outer edge.
  const int left = current_visible_bounds.x() - window_bounds.x();
  const int top = current_visible_bounds.y() - window_bounds.y();
  const int right = window_bounds.right() - current_visible_bounds.right();
  const int bottom = window_bounds.bottom() - current_visible_bounds.bottom();
  window_bounds.SetRect(
      visible_bounds.x() - left, visible_bounds.y() - top,
      std::max(1, visible_bounds.width() + left + right),
      std::max(1, visible_bounds.height() + top + bottom));
  widget->SetBounds(window_bounds);

  // The target may have crossed to a monitor with another device scale
  // factor. Correct the residual after Windows has recomputed its frame.
  const gfx::Rect actual_visible_bounds =
      GetVisibleWindowBoundsInScreen(widget);
  if (actual_visible_bounds != visible_bounds) {
    window_bounds = widget->GetWindowBoundsInScreen();
    window_bounds.Offset(visible_bounds.x() - actual_visible_bounds.x(),
                         visible_bounds.y() - actual_visible_bounds.y());
    window_bounds.set_width(std::max(
        1, window_bounds.width() + visible_bounds.width() -
               actual_visible_bounds.width()));
    window_bounds.set_height(std::max(
        1, window_bounds.height() + visible_bounds.height() -
               actual_visible_bounds.height()));
    widget->SetBounds(window_bounds);
  }
}

LRESULT CALLBACK ElectronWindowSubclassProc(HWND hwnd,
                                             UINT message,
                                             WPARAM w_param,
                                             LPARAM l_param,
                                             UINT_PTR subclass_id,
                                             DWORD_PTR) {
  int64_t handled_result = 0;
  if (XenonElectronWindowHost::GetInstance()
          ->HandleNativeNonClientMessage(
              static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd)),
              message, static_cast<uint64_t>(w_param),
              static_cast<int64_t>(l_param), &handled_result)) {
    return static_cast<LRESULT>(handled_result);
  }
  if (message == WM_NCDESTROY) {
    ::RemoveWindowSubclass(hwnd, ElectronWindowSubclassProc, subclass_id);
  }
  const LRESULT result =
      ::DefSubclassProc(hwnd, message, w_param, l_param);
  XenonElectronWindowHost::GetInstance()->OnNativeWindowMessage(
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd)), message,
      static_cast<uint64_t>(w_param), static_cast<int64_t>(l_param));
  return result;
}
#else
gfx::Rect GetVisibleWindowBoundsInScreen(views::Widget* widget) {
  return widget ? widget->GetWindowBoundsInScreen() : gfx::Rect();
}

void SetVisibleWindowBounds(views::Widget* widget,
                            const gfx::Rect& visible_bounds) {
  if (widget && !visible_bounds.IsEmpty() &&
      widget->GetWindowBoundsInScreen() != visible_bounds) {
    widget->SetBounds(visible_bounds);
  }
}
#endif

#if BUILDFLAG(IS_WIN)
void ResizeNativeHostChildren(views::Widget* widget) {
  HWND host = widget ? views::HWNDForWidget(widget) : nullptr;
  RECT client = {};
  if (!host || !::GetClientRect(host, &client)) {
    return;
  }
  const int width = client.right - client.left;
  const int height = client.bottom - client.top;
  for (HWND child = ::GetWindow(host, GW_CHILD); child;
       child = ::GetWindow(child, GW_HWNDNEXT)) {
    ::SetWindowPos(child, nullptr, 0, 0, width, height,
                   SWP_NOACTIVATE | SWP_NOZORDER);
  }
}

#endif

ui::ImageModel LoadMenuIcon(const base::DictValue& dict) {
  const std::string* path = dict.FindString("icon");
  if (!path || path->empty()) {
    return ui::ImageModel();
  }
  std::optional<std::vector<uint8_t>> bytes =
      base::ReadFileToBytes(base::FilePath::FromUTF8Unsafe(*path));
  if (!bytes || bytes->empty()) {
    return ui::ImageModel();
  }
  const SkBitmap bitmap = gfx::PNGCodec::Decode(*bytes);
  if (bitmap.isNull() || bitmap.empty()) {
    return ui::ImageModel();
  }
  return ui::ImageModel::FromImageSkia(
      gfx::ImageSkia::CreateFrom1xBitmap(bitmap));
}

}  // namespace

class XenonElectronWindowHost::HostedWebContentsObserver
    : public content::WebContentsObserver {
 public:
  HostedWebContentsObserver(XenonElectronWindowHost* owner,
                            int32_t window_id,
                            content::WebContents* web_contents)
      : content::WebContentsObserver(web_contents),
        owner_(owner),
        window_id_(window_id) {}

  ~HostedWebContentsObserver() override {
    ConfigureElectronKeyboardInput(web_contents(), "", 0, false);
  }

  void ReadyToCommitNavigation(
      content::NavigationHandle* navigation_handle) override {
    if (!navigation_handle->IsSameDocument()) {
      owner_->ApplyKeyboardFilter(window_id_, true);
    }
    if (web_contents()) {
      blink::web_pref::WebPreferences prefs =
          web_contents()->GetOrCreateWebPreferences();
      if (!prefs.allow_scripts_to_close_windows) {
        prefs.allow_scripts_to_close_windows = true;
        web_contents()->SetWebPreferences(prefs);
      }
    }
  }

  void DidFinishNavigation(
      content::NavigationHandle* navigation_handle) override {
    // A speculative main frame or OOPIF must not be resumed until commit has
    // attached its local main frame and bound its browser host.
    if (navigation_handle && navigation_handle->HasCommitted()) {
      const auto alive = weak_factory_.GetWeakPtr();
      owner_->ApplyBackgroundThrottling(window_id_);
      if (!alive) {
        return;
      }
    }
    // ReadyToCommitNavigation also runs before commits that can still fail.
    // Restore the surviving page's filter without canceling its fresh input.
    owner_->ApplyKeyboardFilter(window_id_, false, false);
    if (navigation_handle && navigation_handle->IsInPrimaryMainFrame() &&
        navigation_handle->HasCommitted() && web_contents()) {
      blink::web_pref::WebPreferences prefs =
          web_contents()->GetOrCreateWebPreferences();
      if (!prefs.allow_scripts_to_close_windows) {
        prefs.allow_scripts_to_close_windows = true;
        web_contents()->SetWebPreferences(prefs);
      }
    }
    if (navigation_handle && navigation_handle->IsInPrimaryMainFrame()) {
      if (navigation_handle->GetNetErrorCode() != net::OK) {
        NotifyLoadFailure(navigation_handle->GetURL(),
                          navigation_handle->GetNetErrorCode());
      }
      SchedulePendingUserAgent();
      if (navigation_handle->HasCommitted()) {
        auto entry = owner_->windows_.find(window_id_);
        if (entry != owner_->windows_.end() && entry->second.has_loaded_url) {
          entry->second.committed_url =
              navigation_handle->IsErrorPage()
                  ? std::string()
                  : navigation_handle->GetURL().spec();
          owner_->UpdateWindowPairing(window_id_);
        }
      }
    }
  }

  void DidStopLoading() override { SchedulePendingUserAgent(); }

  void RenderFrameCreated(content::RenderFrameHost* frame) override {
    auto entry = owner_->windows_.find(window_id_);
    if (entry != owner_->windows_.end() && frame->IsActive()) {
      content::SetRenderWidgetHiddenSurfaceAllocationAllowed(
          frame->GetRenderWidgetHost(),
          !entry->second.close_prepared &&
              (entry->second.initial_paint_pending ||
               !entry->second.web_preferences.FindBool("backgroundThrottling")
                    .value_or(true)));
      frame->GetRenderWidgetHost()->SetBackgroundThrottling(
          entry->second.close_prepared ||
          (!entry->second.ever_shown &&
           !entry->second.paint_when_initially_hidden) ||
          entry->second.web_preferences.FindBool("backgroundThrottling")
              .value_or(true));
      // A new iframe can share an existing widget. Installing its filter must
      // not cancel input already queued for another frame in that document.
      owner_->ApplyKeyboardFilter(window_id_, false, false);
    }
  }

  void DOMContentLoaded(content::RenderFrameHost* render_frame_host) override {
    if (!IsLoadedPrimaryMainFrame(render_frame_host)) {
      return;
    }
    owner_->NotifyEvent(window_id_, "web-contents-dom-ready", base::Value());
  }

  void DidFinishLoad(content::RenderFrameHost* render_frame_host,
                     const GURL&) override {
    if (!IsLoadedPrimaryMainFrame(render_frame_host) ||
        render_frame_host->IsErrorDocument()) {
      return;
    }

    owner_->NotifyEvent(window_id_, "web-contents-did-finish-load",
                        base::Value());
  }

  void DidFailLoad(content::RenderFrameHost* frame,
                   const GURL& url,
                   int error) override {
    if (IsLoadedPrimaryMainFrame(frame) && !frame->IsErrorDocument()) {
      NotifyLoadFailure(url, error);
    }
  }

  void TitleWasSet(content::NavigationEntry* entry) override {
    auto window = owner_->windows_.find(window_id_);
    if (!web_contents() || window == owner_->windows_.end() ||
        !window->second.has_loaded_url) {
      return;
    }
    // Electron uses the raw entry title, with a filename fallback only for
    // untitled file pages. GetTitle() on WebContents may substitute a network
    // URL, which must not become the native window's title.
    if (!entry) {
      entry = web_contents()->GetController().GetLastCommittedEntry();
    }
    std::u16string title;
    bool explicit_set = true;
    if (entry) {
      title = entry->GetTitle();
      if (title.empty() && entry->GetURL().SchemeIsFile()) {
        title = base::UTF8ToUTF16(entry->GetURL().ExtractFileName());
        explicit_set = false;
      }
    }
    base::DictValue details;
    details.Set("title", base::UTF16ToUTF8(title));
    details.Set("explicitSet", explicit_set);
    // Main must emit the cancellable BrowserWindow event before changing the
    // native title. It applies the default through the normal set-title call.
    owner_->NotifyEvent(window_id_, "web-contents-page-title-updated",
                        base::Value(std::move(details)));
  }

 private:
  void NotifyLoadFailure(const GURL& url, int error) {
    owner_->NotifyEvent(
        window_id_, "web-contents-did-fail-load",
        base::Value(base::DictValue()
                        .Set("errorCode", error)
                        .Set("errorDescription", net::ErrorToShortString(error))
                        .Set("validatedURL", url.spec())
                        .Set("isMainFrame", true)));
  }

  void SchedulePendingUserAgent() {
    auto entry = owner_->windows_.find(window_id_);
    if (entry == owner_->windows_.end() ||
        !entry->second.user_agent_update_pending) {
      return;
    }
    // NavigationController clears failed/pending entries after observer
    // notification. Recheck on a fresh task, including whether another
    // navigation started before it ran.
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE,
        base::BindOnce(&HostedWebContentsObserver::ApplyPendingUserAgent,
                       weak_factory_.GetWeakPtr()));
  }

  void ApplyPendingUserAgent() {
    if (web_contents()) {
      owner_->ApplyPendingUserAgent(window_id_, web_contents());
    }
  }

  bool IsLoadedPrimaryMainFrame(
      content::RenderFrameHost* render_frame_host) const {
    if (!render_frame_host || !web_contents() ||
        web_contents()->GetPrimaryMainFrame() != render_frame_host) {
      return false;
    }
    auto entry = owner_->windows_.find(window_id_);
    if (entry == owner_->windows_.end() || !entry->second.has_loaded_url) {
      return false;
    }
    return web_contents()->GetLastCommittedURL().spec() != "about:blank";
  }

  raw_ptr<XenonElectronWindowHost> owner_;
  const int32_t window_id_;
  base::WeakPtrFactory<HostedWebContentsObserver> weak_factory_{this};
};

class XenonElectronWindowHost::PopupMenuSession
    : public ui::SimpleMenuModel::Delegate {
 public:
  PopupMenuSession(XenonElectronWindowHost* host, int32_t window_id)
      : host_(host), window_id_(window_id) {}

  PopupMenuSession(const PopupMenuSession&) = delete;
  PopupMenuSession& operator=(const PopupMenuSession&) = delete;
  ~PopupMenuSession() override = default;

  int32_t window_id() const { return window_id_; }

  void BuildAndRun(views::Widget* widget,
                   const base::ListValue& items,
                   const gfx::Point& anchor) {
    model_ = std::make_unique<ui::SimpleMenuModel>(this);
    AppendItems(model_.get(), items);
    runner_ = std::make_unique<XenonMenuRunner>(
        model_.get(), views::MenuRunner::CONTEXT_MENU,
        base::BindRepeating(&PopupMenuSession::OnRunnerClosed,
                            base::Unretained(this)));
    runner_->RunMenuAt(widget, nullptr, gfx::Rect(anchor, gfx::Size()),
                       views::MenuAnchorPosition::kTopLeft,
                       ui::mojom::MenuSourceType::kMouse);
  }

  bool IsCommandIdChecked(int command_id) const override {
    auto it = checked_.find(command_id);
    return it != checked_.end() && it->second;
  }
  bool IsCommandIdEnabled(int command_id) const override {
    auto it = enabled_.find(command_id);
    return it == enabled_.end() || it->second;
  }
  bool IsCommandIdVisible(int command_id) const override {
    auto it = visible_.find(command_id);
    return it == visible_.end() || it->second;
  }
  void ExecuteCommand(int command_id, int event_flags) override {
    base::DictValue args;
    args.Set("commandId", command_id);
    args.Set("shiftKey", (event_flags & ui::EF_SHIFT_DOWN) != 0);
    args.Set("ctrlKey", (event_flags & ui::EF_CONTROL_DOWN) != 0);
    args.Set("altKey", (event_flags & ui::EF_ALT_DOWN) != 0);
    args.Set("metaKey", (event_flags & ui::EF_COMMAND_DOWN) != 0);
    host_->NotifyEvent(window_id_, "native-menu-command",
                       base::Value(std::move(args)));
  }

 private:
  void AppendItems(ui::SimpleMenuModel* model, const base::ListValue& items) {
    for (const base::Value& value : items) {
      if (!value.is_dict()) {
        continue;
      }
      const base::DictValue& dict = value.GetDict();
      const std::string* type_ptr = dict.FindString("type");
      const std::string type = type_ptr ? *type_ptr : "normal";
      if (type == "separator") {
        model->AddSeparator(ui::NORMAL_SEPARATOR);
        continue;
      }
      const int id = FindInteger(dict, "id").value_or(0);
      if (id <= 0) {
        continue;
      }
      const std::string* label_ptr = dict.FindString("label");
      const std::u16string label =
          base::UTF8ToUTF16(label_ptr ? *label_ptr : std::string());
      enabled_[id] = dict.FindBool("enabled").value_or(true);
      visible_[id] = dict.FindBool("visible").value_or(true);
      checked_[id] = dict.FindBool("checked").value_or(false);
      const ui::ImageModel icon = LoadMenuIcon(dict);
      if (type == "submenu") {
        auto sub = std::make_unique<ui::SimpleMenuModel>(this);
        if (const base::ListValue* submenu = dict.FindList("submenu")) {
          AppendItems(sub.get(), *submenu);
        }
        if (!icon.IsEmpty()) {
          model->AddSubMenuWithIcon(id, label, sub.get(), icon);
        } else {
          model->AddSubMenu(id, label, sub.get());
        }
        submenus_.push_back(std::move(sub));
        continue;
      }
      if (type == "checkbox") {
        model->AddCheckItem(id, label);
        continue;
      }
      if (type == "radio") {
        model->AddRadioItem(id, label,
                            FindInteger(dict, "groupId").value_or(0));
        continue;
      }
      if (!icon.IsEmpty()) {
        model->AddItemWithIcon(id, label, icon);
      } else {
        model->AddItem(id, label);
      }
    }
  }

  void OnRunnerClosed() { host_->OnPopupMenuClosed(this); }

  const raw_ptr<XenonElectronWindowHost> host_;
  const int32_t window_id_;
  std::unique_ptr<ui::SimpleMenuModel> model_;
  std::vector<std::unique_ptr<ui::SimpleMenuModel>> submenus_;
  std::unique_ptr<XenonMenuRunner> runner_;
  std::map<int, bool> checked_;
  std::map<int, bool> enabled_;
  std::map<int, bool> visible_;
};

XenonElectronWindowHost* XenonElectronWindowHost::GetInstance() {
  static base::NoDestructor<XenonElectronWindowHost> instance;
  return instance.get();
}

XenonElectronWindowHost::XenonElectronWindowHost() = default;

XenonElectronWindowHost::Entry::Entry() = default;
XenonElectronWindowHost::Entry::~Entry() = default;

XenonElectronWindowHost::~XenonElectronWindowHost() {
  popup_menu_.reset();
  for (auto& [id, entry] : windows_) {
    if (entry.widget) {
      entry.widget->RemoveObserver(this);
    }
  }
}

void XenonElectronWindowHost::ObserveWebContents(
    int32_t window_id,
    content::WebContents* contents) {
#if BUILDFLAG(IS_WIN) || BUILDFLAG(IS_LINUX)
  // Electron keeps covered windows visible on these platforms. Only macOS
  // additionally hides a page when its native window becomes occluded.
  content::SetWebContentsOcclusionEnabled(contents, false);
#endif
  windows_.at(window_id).web_contents_observer =
      std::make_unique<HostedWebContentsObserver>(this, window_id, contents);
}

void XenonElectronWindowHost::ApplyBackgroundThrottling(int32_t window_id) {
  auto it = windows_.find(window_id);
  if (it == windows_.end() || !it->second.web_contents_observer) {
    return;
  }
  const bool allowed =
      it->second.close_prepared ||
      (!it->second.ever_shown && !it->second.paint_when_initially_hidden) ||
      it->second.web_preferences.FindBool("backgroundThrottling")
          .value_or(true);
  auto* contents = it->second.web_contents_observer->web_contents();
  if (contents && contents->GetPrimaryMainFrame()) {
    std::vector<content::GlobalRenderFrameHostId> frames;
    contents->GetPrimaryMainFrame()->ForEachRenderFrameHost(
        [&frames](content::RenderFrameHost* frame) {
          if (frame->IsActive()) {
            frames.push_back(frame->GetGlobalId());
          }
        });
    for (const auto& id : frames) {
      if (auto* frame = content::RenderFrameHost::FromID(id)) {
        frame->GetRenderWidgetHost()->SetBackgroundThrottling(allowed);
      }
    }
  }
  it = windows_.find(window_id);
  if (it == windows_.end()) {
    return;
  }
  if (it->second.widget) {
    if (auto* compositor = it->second.widget->GetCompositor()) {
      compositor->SetBackgroundThrottling(allowed);
    }
  }
  UpdateContentsVisibility(window_id);
}

void XenonElectronWindowHost::UpdateContentsVisibility(
    int32_t window_id,
    std::optional<bool> widget_visible) {
  const auto found = windows_.find(window_id);
  if (found == windows_.end() || !found->second.web_contents_observer) {
    return;
  }
  const auto& entry = found->second;
  auto* contents = entry.web_contents_observer->web_contents();
  if (!contents || contents->IsBeingDestroyed()) {
    return;
  }
  const bool allocate_hidden_surface =
      !entry.close_prepared &&
      (entry.initial_paint_pending ||
       !entry.web_preferences.FindBool("backgroundThrottling").value_or(true));
  if (auto* main_frame = contents->GetPrimaryMainFrame()) {
    main_frame->ForEachRenderFrameHost(
        [allocate_hidden_surface](content::RenderFrameHost* frame) {
          if (frame->IsActive()) {
            content::SetRenderWidgetHiddenSurfaceAllocationAllowed(
                frame->GetRenderWidgetHost(), allocate_hidden_surface);
          }
        });
  }
  if (entry.initial_paint_pending && !entry.close_prepared && entry.widget &&
      !entry.widget->IsMinimized()) {
    // Preserve Chromium's initial renderer visibility until an explicit
    // hide/minimize or the first show ends this construction phase.
    return;
  }
  // A WebDialog's native child can become visible without updating its
  // WebContents (notably after an initially hidden about:blank host). Keep
  // Electron's document lifecycle tied to the owning Widget on every platform.
  // Background throttling is handled by RenderWidgetHost, so always preserve
  // the true requested visibility here, including for unthrottled windows.
  bool visible = entry.has_loaded_url && !entry.close_prepared &&
                 entry.widget && !entry.widget->IsMinimized() &&
                 widget_visible.value_or(entry.widget->IsVisible());
  std::set<int32_t> visited{window_id};
  for (int32_t parent_id = entry.parent_id;
       visible && parent_id && visited.insert(parent_id).second;) {
    const auto parent = windows_.find(parent_id);
    if (parent == windows_.end() || !parent->second.widget) {
      break;
    }
    visible =
        !parent->second.close_prepared && !parent->second.widget->IsMinimized();
    parent_id = parent->second.parent_id;
  }
  // Visibility callbacks may destroy the window. Do not use the Entry again.
  if (visible) {
    contents->WasShown();
  } else {
    contents->WasHidden();
  }
}

void XenonElectronWindowHost::ApplyKeyboardFilter(int32_t window_id,
                                                  bool cancel,
                                                  bool cancel_pending) {
  auto entry = windows_.find(window_id);
  if (entry == windows_.end() || !entry->second.web_contents_observer) {
    return;
  }
  auto* contents = entry->second.web_contents_observer->web_contents();
  if (!contents) {
    return;
  }
  ConfigureElectronKeyboardInput(
      contents, entry->second.container_id, window_id,
      !cancel && entry->second.observes_before_input &&
          !entry->second.close_prepared,
      cancel_pending);
}

void XenonElectronWindowHost::UpdateUserAgent(int32_t window_id,
                                              content::WebContents* contents,
                                              const std::string& user_agent) {
  Entry& entry = windows_.at(window_id);
  entry.user_agent = user_agent;
  entry.user_agent_update_pending = true;
  ApplyPendingUserAgent(window_id, contents);
}

void XenonElectronWindowHost::ApplyPendingUserAgent(
    int32_t window_id,
    content::WebContents* contents) {
  auto it = windows_.find(window_id);
  if (it == windows_.end() || !it->second.user_agent_update_pending) {
    return;
  }
  auto& controller = contents->GetController();
  if (it->second.has_loaded_url &&
      (contents->IsLoading() || controller.GetPendingEntry())) {
    // SetUserAgentOverride can reload an in-flight navigation. For an existing
    // document Chromium discards the pending entry before reloading the last
    // committed one, so an initial about:blank can replace loadURL's real page.
    // A committed document can also still be loading; reloading it would run
    // initialization and beforeunload handlers again. Wait until loading stops.
    return;
  }
  // Before the first loadURL, only the native host's initial blank document
  // exists. Apply its default UA now so the first application request uses it.
  Entry& entry = it->second;
  blink::UserAgentOverride override;
  override.ua_string_override = entry.user_agent;
  if (!entry.user_agent.empty()) {
    override.ua_metadata_override = embedder_support::GetUserAgentMetadata();
  }
  entry.user_agent_update_pending = false;
  contents->SetUserAgentOverride(override, false);
}

views::Widget* XenonElectronWindowHost::FindWidget(int32_t window_id) const {
  auto it = windows_.find(window_id);
  return it == windows_.end() ? nullptr : it->second.widget.get();
}

bool XenonElectronWindowHost::CanActivateWindowFromMenu(
    int32_t window_id) const {
  if (shutting_down_ || browser_shutdown::IsTryingToQuit()) {
    return false;
  }
  auto it = windows_.find(window_id);
  if (it == windows_.end()) {
    return false;
  }
  const Entry& entry = it->second;
  return entry.widget && !entry.widget->IsClosed() && entry.has_loaded_url &&
         entry.ever_shown && entry.parent_id == 0 &&
         !entry.sync_bounds_with_parent && !entry.close_authorized &&
         !entry.close_prepared &&
         !closing_containers_.contains(entry.container_id);
}

std::vector<XenonElectronWindowHost::WindowMenuEntry>
XenonElectronWindowHost::GetWindowMenuEntries() const {
  std::vector<WindowMenuEntry> entries;
  for (const auto& [id, entry] : windows_) {
    if (!CanActivateWindowFromMenu(id)) {
      continue;
    }
    // The delegate is the source of the native title, including explicit
    // BrowserWindow.setTitle() and accepted page-title updates.
    auto* delegate = entry.widget->widget_delegate();
    entries.push_back(
        {id, delegate ? delegate->GetWindowTitle() : std::u16string()});
  }
  return entries;
}

bool XenonElectronWindowHost::ActivateWindowFromMenu(int32_t window_id) {
  if (!CanActivateWindowFromMenu(window_id)) {
    return false;
  }
  if (FindWidget(window_id)->IsMinimized()) {
    FindWidget(window_id)->Restore();
  }
  // Each native operation can run observers which close or replace windows.
  // Keep only the monotonically allocated ID across those calls.
  if (!CanActivateWindowFromMenu(window_id)) {
    return false;
  }
  FindWidget(window_id)->Show();
  if (!CanActivateWindowFromMenu(window_id)) {
    return false;
  }
  FindWidget(window_id)->Activate();
  return true;
}

int32_t XenonElectronWindowHost::FindEntryWindowForContainer(
    const std::string& container_id) const {
  int32_t owned_entry = 0;
  for (const auto& [id, entry] : windows_) {
    if (!entry.widget || !entry.has_loaded_url || !entry.ever_shown ||
        entry.close_authorized || entry.container_id != container_id) {
      continue;
    }
    // Prefer a shown top-level content window. A loaded owned surface is only
    // a fallback for apps whose top-level native host never navigates.
    if (entry.parent_id == 0 && !entry.sync_bounds_with_parent) {
      return id;
    }
    if (owned_entry == 0) {
      owned_entry = id;
    }
  }
  return owned_entry;
}

bool XenonElectronWindowHost::ActivateEntryWindow(int32_t window_id) {
  std::vector<int32_t> window_chain;
  std::set<int32_t> visited;
  for (int32_t id = window_id; id > 0 && visited.insert(id).second;) {
    auto it = windows_.find(id);
    if (it == windows_.end() || !it->second.widget) {
      break;
    }
    window_chain.push_back(id);
    id = it->second.parent_id;
  }
  if (window_chain.empty()) {
    return false;
  }

  // Show owner before owned content. Only the selected entry window and its
  // owner chain are activated; unrelated show:false windows in the same
  // container retain normal Electron visibility semantics.
  for (auto it = window_chain.rbegin(); it != window_chain.rend(); ++it) {
    if (auto* widget = FindWidget(*it); widget && widget->IsMinimized()) {
      widget->Restore();
    }
    // Native addons can hide a platform window without updating Views' cached
    // visibility. Reuse BrowserWindow.show's platform synchronization too.
    SetVisible(*it, true);
  }
  if (auto* owner = FindWidget(window_chain.back())) {
    owner->Activate();
  }
  return true;
}

std::map<int32_t, XenonElectronWindowHost::Entry>::iterator
XenonElectronWindowHost::FindEntry(views::Widget* widget) {
  return std::find_if(
      windows_.begin(), windows_.end(),
      [widget](const auto& item) { return item.second.widget == widget; });
}

bool XenonElectronWindowHost::CreateHostedWindow(
    content::BrowserContext* context,
    int width,
    int height,
    bool show,
    bool frame,
    bool transparent,
    int32_t parent_id,
    const std::string& title,
    const std::string& container_id,
    int32_t* window_id,
    uint64_t* hwnd,
    std::string* error,
    const std::string& partition,
    bool has_shadow,
    const std::string& title_bar_style,
    bool paint_when_initially_hidden) {
  if (shutting_down_ || browser_shutdown::IsTryingToQuit()) {
    *error = "Electron window host is shutting down";
    return false;
  }
  if (!context) {
    *error = "No browser context for Electron BrowserWindow";
    return false;
  }
#if BUILDFLAG(IS_MAC)
  if (title_bar_style != "default" && title_bar_style != "hidden" &&
      title_bar_style != "hiddenInset") {
    *error = "ERR_NOT_SUPPORTED: unsupported Mac BrowserWindow titleBarStyle";
    return false;
  }
#endif

  gfx::NativeView parent_view = gfx::NativeView();
  if (parent_id > 0) {
    if (views::Widget* parent = FindWidget(parent_id)) {
      parent_view = parent->GetNativeView();
    }
  }

  const int32_t id = next_id_++;
  Entry& entry = windows_[id];
  entry.initializing_bounds = true;
  entry.frameless = !frame;
  entry.transparent = transparent;
  entry.parent_id = parent_id;
  entry.container_id = container_id;
  entry.ever_shown = show;
  entry.paint_when_initially_hidden = paint_when_initially_hidden;
  entry.initial_paint_pending = !show && paint_when_initially_hidden;
  entry.legacy_parent_pairing = transparent && parent_id > 0;
  entry.sync_bounds_with_parent = entry.legacy_parent_pairing;

  base::DictValue options;
  options.Set("title", title);
  options.Set("width", width > 0 ? width : 800);
  options.Set("height", height > 0 ? height : 600);
  options.Set("modal", false);
  options.Set("frame", frame);
  options.Set("dwm", !transparent);
  options.Set("transparent", transparent);
  // DWM rounded clipping is only meaningful for an owned overlay that follows
  // its native parent. Top-level transparent canvases stay unrounded.
  options.Set("systemRoundedCorners",
              transparent && !frame && parent_id > 0);
  options.Set("resizable", true);
  options.Set("minimizable", true);
  options.Set("maximizable", true);
  options.Set("showCloseButton", true);
#if BUILDFLAG(IS_MAC)
  // Views enables WindowServer shadows for TYPE_WINDOW, including frameless
  // windows. Preserve Electron's explicit hasShadow option and true default.
  options.Set("shadow", has_shadow);
#else
  options.Set("shadow", false);
#endif
  // Construct the final Widget and WebContents now, but do not paint the
  // initial about:blank surface. This keeps the HWND stable for native addons
  // and avoids replacing a live Views client tree during loadURL/loadFile.
  options.Set("show", false);
  options.Set("skipTaskbar", transparent || parent_id > 0);
  // Native addons can attach opaque child windows and use GDI rendering.
  // Retain their backing bitmap while the web surface stays GPU accelerated.
  options.Set("preserveNativeChildContent", true);

  ipc::ResolveElectronSessionPartition(context, container_id, partition);
  content::WebContents::CreateParams contents_params(context);
  // Electron permits the initially hidden window to paint by default. The
  // renderer visibility is independent from its hidden native Widget.
  contents_params.initially_hidden = !entry.initial_paint_pending;
  contents_params.site_instance = ipc::CreateElectronSessionSiteInstance(
      context, container_id, partition, GURL("about:blank"));
  auto contents = content::WebContents::Create(contents_params);
#if BUILDFLAG(ENABLE_XENON_SERVICE)
  XenonManager::GetInstance()->RegisterElectronDevToolsTarget(contents.get(),
                                                            container_id);
#endif
  XenonWebDialog::ShowWithOptions(context, GURL("about:blank"), options,
                                  &entry.widget, parent_view,
                                  base::OnceClosure(), std::move(contents));
  if (!entry.widget) {
    windows_.erase(id);
    *error = "Failed to create Electron BrowserWindow widget";
    return false;
  }
  auto* dialog_view =
      static_cast<views::WebDialogView*>(entry.widget->widget_delegate());
  if (!dialog_view || !dialog_view->web_contents()) {
    entry.widget->CloseNow();
    windows_.erase(id);
    *error = "Failed to create Electron BrowserWindow WebContents";
    return false;
  }
  XenonWebDialog::SetHostedCloseRequestHandler(
      entry.widget, base::BindRepeating(&XenonElectronWindowHost::RequestClose,
                                        base::Unretained(this), id));
#if BUILDFLAG(IS_MAC)
  if (!ConfigureMacWindowTitleBar(entry.widget, title_bar_style, error)) {
    entry.widget->CloseNow();
    windows_.erase(id);
    return false;
  }
#endif
  // WebDialog's default is its initial size; Electron defaults to no minimum.
  XenonWebDialog::SetHostedMinimumSize(entry.widget, gfx::Size());
  ObserveWebContents(id, dialog_view->web_contents());
  blink::web_pref::WebPreferences prefs =
      dialog_view->web_contents()->GetOrCreateWebPreferences();
  prefs.allow_scripts_to_close_windows = true;
  dialog_view->web_contents()->SetWebPreferences(prefs);
  const std::string default_ua =
      xenon::XenonManager::GetInstance()->GetDefaultUserAgent(container_id);
  if (!default_ua.empty()) {
    UpdateUserAgent(id, dialog_view->web_contents(), default_ua);
  }
  XenonWebDialog::SetHostedContentVisible(entry.widget, false);
  if (show) {
    entry.widget->Show();
  }
  entry.widget->AddObserver(this);

#if BUILDFLAG(IS_WIN)
  HWND native = views::HWNDForWidget(entry.widget);
  entry.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(native));
#if BUILDFLAG(ENABLE_XENON_SERVICE)
  if (native && !gfx::RenderingWindowManager::GetInstance()
                     ->SetNativeChildClippingEnabled(native, true)) {
    LOG(WARNING) << "Failed to enable native child clipping for window id=" << id;
  }
#endif
  if (native &&
      !::SetWindowSubclass(native, ElectronWindowSubclassProc,
                           kElectronWindowSubclassId, 0)) {
    LOG(WARNING) << "Failed to subclass Electron BrowserWindow id=" << id;
  }
  if (parent_id > 0) {
    auto parent_it = windows_.find(parent_id);
    if (parent_it != windows_.end() && parent_it->second.hwnd) {
      HWND parent_hwnd = reinterpret_cast<HWND>(
          static_cast<uintptr_t>(parent_it->second.hwnd));
      if (native && parent_hwnd) {
        ::SetWindowLongPtr(native, GWLP_HWNDPARENT,
                           reinterpret_cast<LONG_PTR>(parent_hwnd));
      }
    }
  }
  if (entry.frameless) {
    ConfigureFramelessDwmWindow(
        native, entry.transparent && entry.sync_bounds_with_parent);
  }
  if (native && entry.frameless && !entry.has_loaded_url) {
    // Keep WS_THICKFRAME for resize semantics and the DWM shadow, but force a
    // new WM_NCCALCSIZE through our subclass so a frameless native host has no
    // one-pixel non-client strip inside its visible DWM bounds.
    ::SetWindowPos(native, nullptr, 0, 0, 0, 0,
                   SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                       SWP_NOACTIVATE);
  }
#else
  entry.hwnd = 0;
#endif

  // NativeFrameView::GetWindowBoundsForClientBounds uses AdjustWindowRectEx
  // and can inflate a translucent HWND. Preserve the BrowserWindow dimensions
  // requested by the application. Owned overlays follow the parent instead.
  if (!entry.sync_bounds_with_parent) {
    gfx::Rect visible = GetVisibleWindowBoundsInScreen(entry.widget);
    if (width > 0) {
      visible.set_width(width);
    }
    if (height > 0) {
      visible.set_height(height);
    }
    SetVisibleWindowBounds(entry.widget, visible);
  }

  // An owned overlay starts on its parent's visible DWM edge. The two HWNDs
  // can have different invisible resize-frame insets even when their
  // GetWindowRect values are identical.
  if (entry.sync_bounds_with_parent) {
    if (views::Widget* parent = FindWidget(entry.parent_id)) {
      SetVisibleWindowBounds(entry.widget,
                             GetVisibleWindowBoundsInScreen(parent));
    }
  }
  entry.bounds = GetVisibleWindowBoundsInScreen(entry.widget);
  entry.normal_bounds = entry.bounds;
  entry.initializing_bounds = false;

  if (auto app_id = app_user_model_ids_.find(container_id);
      app_id != app_user_model_ids_.end()) {
    SetAppUserModelIdForContainer(container_id, app_id->second);
  }
  *window_id = id;
  *hwnd = entry.hwnd;
  *error = std::string();
  LOG(INFO) << "Electron BrowserWindow id=" << id << " hwnd=" << entry.hwnd
            << " container=" << container_id << " webdialog-pending"
            << " frame=" << frame << " transparent=" << transparent
            << " hasShadow=" << options.FindBool("shadow").value_or(true)
            << " titleBarStyle=" << title_bar_style;
  return true;
}

void XenonElectronWindowHost::SetAppUserModelIdForContainer(
    const std::string& container_id, const std::string& app_id) {
  app_user_model_ids_[container_id] = app_id;
#if BUILDFLAG(IS_WIN)
  for (const auto& [id, entry] : windows_) {
    if (entry.container_id == container_id && entry.widget) {
      ui::win::SetAppIdForWindow(base::UTF8ToWide(app_id),
                                views::HWNDForWidget(entry.widget));
    }
  }
#endif
}

void XenonElectronWindowHost::LoadURL(int32_t window_id,
                                      const std::string& url) {
  LoadURLAsync(window_id, url, {});
}

void XenonElectronWindowHost::LoadURLAsync(
    int32_t window_id,
    const std::string& url,
    base::OnceCallback<void(base::Value, std::string)> reply) {
  if (auto* guest = ipc::XenonElectronGuest::FromId(window_id)) {
    guest->LoadURL(url, std::move(reply));
    return;
  }
  auto it = windows_.find(window_id);
  if (it == windows_.end() || !it->second.widget) {
    LOG(ERROR) << "LoadURL unknown Electron window id=" << window_id;
    if (reply) {
      std::move(reply).Run(base::Value(), "BrowserWindow has been destroyed");
    }
    return;
  }
  Entry& entry = it->second;
  views::Widget* widget = entry.widget;
  auto* dialog_view =
      static_cast<views::WebDialogView*>(widget->widget_delegate());
  content::WebContents* web_contents =
      dialog_view ? dialog_view->web_contents() : nullptr;
  if (!web_contents) {
    LOG(ERROR) << "LoadURL Electron window has no WebContents id=" << window_id;
    if (reply) {
      std::move(reply).Run(base::Value(), "BrowserWindow has no WebContents");
    }
    return;
  }
  const bool is_initial_navigation = !entry.has_loaded_url;
  const auto weak_contents = web_contents->GetWeakPtr();
  entry.has_loaded_url = true;
  XenonWebDialog::SetHostedContentVisible(widget, true);
  const GURL destination(url);
  XenonWebDialog::SetHostedContentURL(widget, destination);
  // Initial preferences can be cached before the native host is registered.
  web_contents->OnWebPreferencesChanged();
  blink::web_pref::WebPreferences prefs =
      web_contents->GetOrCreateWebPreferences();
  if (!prefs.allow_scripts_to_close_windows) {
    prefs.allow_scripts_to_close_windows = true;
    web_contents->SetWebPreferences(prefs);
  }
  if (!entry.user_agent.empty()) {
    UpdateUserAgent(window_id, web_contents, entry.user_agent);
  }
  LOG(INFO) << "Electron BrowserWindow loadURL id=" << window_id
            << " url=" << url;
  content::NavigationController::LoadURLParams params(destination);
  params.transition_type = ui::PageTransitionFromInt(
      ui::PAGE_TRANSITION_TYPED | ui::PAGE_TRANSITION_FROM_ADDRESS_BAR);
  // Electron WebContents::LoadURL always opts the navigation into the
  // WebContents user-agent override. This also lets a setUserAgent() call made
  // while the navigation is in flight update/reload it consistently.
  params.override_user_agent = content::NavigationController::UA_OVERRIDE_TRUE;
  if (is_initial_navigation) {
    // Replace the initial about:blank navigation entry so that the window's
    // session history length remains 1. Under WHATWG HTML specification
    // (#script-closable), a top-level browsing context with history length == 1
    // is natively script-closable by window.close().
    params.should_replace_current_entry = true;
  }
  // Activating can synchronously dispatch native events. Finish using the
  // Entry before starting a navigation that can destroy or replace it.
  if (entry.ever_shown &&
      (pending_activate_ ||
       pending_activate_containers_.contains(entry.container_id))) {
    pending_activate_ = false;
    pending_activate_containers_.erase(entry.container_id);
    ActivateEntryWindow(window_id);
  }
  UpdateContentsVisibility(window_id);
  if (!weak_contents || weak_contents->IsBeingDestroyed()) {
    if (reply) {
      std::move(reply).Run(
          base::Value(), "ERR_ABORTED: window was destroyed before navigation");
    }
    return;
  }
  ipc::LoadElectronURL(weak_contents.get(), params, std::move(reply));
}

void XenonElectronWindowHost::WaitForMainFrameRuntime(
    int32_t window_id,
    base::OnceCallback<void(base::Value, std::string)> reply) {
  content::WebContents* contents = nullptr;
  if (auto* guest = ipc::XenonElectronGuest::FromId(window_id)) {
    contents = guest->web_contents();
  } else {
    auto entry = windows_.find(window_id);
    if (entry != windows_.end() && !entry->second.close_prepared &&
        entry->second.web_contents_observer) {
      contents = entry->second.web_contents_observer->web_contents();
    }
  }
  if (!contents || contents->IsBeingDestroyed()) {
    std::move(reply).Run(base::Value(),
                         "ERR_CONTEXT_DESTROYED: WebContents is unavailable");
    return;
  }
  ipc::WaitForElectronDocumentRegistration(
      contents->GetPrimaryMainFrame(),
      base::BindOnce(
          [](base::OnceCallback<void(base::Value, std::string)> reply,
             std::string endpoint) {
            if (endpoint.empty()) {
              std::move(reply).Run(
                  base::Value(),
                  "ERR_CONTEXT_DESTROYED: main-frame runtime is unavailable");
            } else {
              std::move(reply).Run(base::Value(std::move(endpoint)), "");
            }
          },
          std::move(reply)));
}

void XenonElectronWindowHost::OnFirstNonEmptyLayout(
    content::RenderFrameHost* frame) {
  if (!frame || !frame->IsActive()) {
    return;
  }
  auto* contents = content::WebContents::FromRenderFrameHost(frame);
  if (!contents || contents->GetPrimaryMainFrame() != frame) {
    return;
  }
  const auto entry = windows_.find(FindWindowIdForWebContents(contents));
  if (entry == windows_.end() || entry->second.close_prepared ||
      entry->second.ready_to_show_emitted || !entry->second.has_loaded_url ||
      !entry->second.web_contents_observer ||
      entry->second.web_contents_observer->web_contents() != contents) {
    return;
  }
  entry->second.ready_to_show_emitted = true;
  NotifyEvent(entry->first, "ready-to-show", base::Value());
}

void XenonElectronWindowHost::SetVisible(int32_t window_id, bool visible) {
  views::Widget* widget = FindWidget(window_id);
  LOG(INFO) << "Electron BrowserWindow SetVisible id=" << window_id
            << " visible=" << visible << (widget ? "" : " (unknown window)");
  if (!widget) {
    return;
  }
  if (visible) {
    widget->Show();
    widget = FindWidget(window_id);
    if (!widget) {
      return;
    }
    widget->Activate();
#if BUILDFLAG(IS_WIN)
    // Match BrowserWindow.show(): make the native window foreground-visible.
    if (widget = FindWidget(window_id); widget) {
      HWND hwnd = views::HWNDForWidget(widget);
      if (hwnd) {
        ::ShowWindow(hwnd, SW_SHOW);
        ::SetForegroundWindow(hwnd);
      }
    }
#endif
  } else {
    windows_.at(window_id).initial_paint_pending = false;
    widget->Hide();
#if BUILDFLAG(IS_WIN)
    // Frameless / DWM / owned HWNDs can remain painted after Widget::Hide().
    if (widget = FindWidget(window_id); widget) {
      if (HWND hwnd = views::HWNDForWidget(widget)) {
        ::ShowWindow(hwnd, SW_HIDE);
      }
    }
#endif
  }
  UpdateContentsVisibility(window_id);
}

bool XenonElectronWindowHost::Call(int32_t window_id,
                                   const std::string& command,
                                   const base::Value& arguments,
                                   base::Value* result,
                                   std::string* error) {
  std::vector<BoundsChange> changes;
  bool success;
  {
    const auto source = windows_.find(window_id);
    base::AutoReset<std::optional<std::string>> collecting_container(
        &bounds_transaction_container_,
        source == windows_.end()
            ? std::nullopt
            : std::make_optional(source->second.container_id));
    base::AutoReset<raw_ptr<std::vector<BoundsChange>>> collecting(
        &bounds_transaction_, &changes);
    success = CallImpl(window_id, command, arguments, result, error);
  }
  if (success) {
    *result = MakeWindowCallReply(window_id, std::move(*result), changes);
  } else {
    // A failed command can still have changed a native window. There is no
    // successful reply to carry these notifications, so use the event route.
    for (const auto& change : changes) {
      DispatchBoundsChange(change);
    }
  }
  return success;
}

bool XenonElectronWindowHost::CallImpl(int32_t window_id,
                                       const std::string& command,
                                       const base::Value& arguments,
                                       base::Value* result,
                                       std::string* error) {
  // Screen queries have no BrowserWindow owner; reserve id zero only for this
  // internal command and leave all ordinary window routing unchanged.
  if (window_id == 0 && command == "screen") {
    return CallElectronScreen(arguments, result, error);
  }
  if (auto* guest = ipc::XenonElectronGuest::FromId(window_id)) {
    return guest->Call(command, arguments, result, error);
  }
  auto it = windows_.find(window_id);
  if (it == windows_.end() || !it->second.widget) {
    *error =
        "Unknown Electron BrowserWindow id=" + base::NumberToString(window_id);
    return false;
  }
  if (command == "hide" || command == "show" || command == "close" ||
      command == "set-always-on-top" || command == "minimize" ||
      command == "focus" || command == "popup-menu") {
    VLOG(1) << "Electron BrowserWindow Call id=" << window_id
            << " command=" << command;
  }
  Entry& entry = it->second;
  views::Widget* widget = entry.widget;
  const base::DictValue* options =
      arguments.is_dict() ? &arguments.GetDict() : nullptr;
  *result = base::Value();
  error->clear();

  if (command == "set-user-agent" || command == "get-user-agent" ||
      command == "get-os-process-id" || command == "set-web-preferences" ||
      command == "observe-before-input" ||
      command == "set-background-throttling" ||
      command == "set-visual-zoom-limits" ||
      command == "get-zoom-level" || command == "set-zoom-level" ||
      command == "edit-command" || command == "reload" ||
      command == "get-background-throttling") {
    auto* dialog_view =
        static_cast<views::WebDialogView*>(widget->widget_delegate());
    content::WebContents* web_contents =
        dialog_view ? dialog_view->web_contents() : nullptr;
    if (!web_contents) {
      *error = "BrowserWindow WebContents is unavailable";
      return false;
    }
    if (command == "observe-before-input") {
#if BUILDFLAG(ENABLE_XENON_SERVICE)
      const auto enabled = options ? options->FindBool("enabled") : std::nullopt;
      if (!enabled) {
        *error = "observe-before-input expects a boolean enabled";
        return false;
      }
      entry.observes_before_input = *enabled;
      // Removing a once-listener while dispatching this very event must not
      // discard its decision or let following key events overtake it.
      ApplyKeyboardFilter(window_id, false, false);
      return true;
#else
      *error = "before-input-event requires ENABLE_XENON_SERVICE";
      return false;
#endif
    }
    if (command == "reload") {
      const bool ignore_cache =
          options && options->FindBool("ignoreCache").value_or(false);
      web_contents->GetController().Reload(
          ignore_cache ? content::ReloadType::BYPASSING_CACHE
                       : content::ReloadType::NORMAL,
          true);
      return true;
    }
    if (command == "edit-command") {
      const std::string* action = options ? options->FindString("action") : nullptr;
      if (!action) {
        *error = "edit-command expects an action";
        return false;
      }
      if (*action == "undo") {
        web_contents->Undo();
      } else if (*action == "redo") {
        web_contents->Redo();
      } else if (*action == "cut") {
        web_contents->Cut();
      } else if (*action == "copy") {
        web_contents->Copy();
      } else if (*action == "paste") {
        web_contents->Paste();
      } else if (*action == "pasteandmatchstyle") {
        web_contents->PasteAndMatchStyle();
      } else if (*action == "delete") {
        web_contents->Delete();
      } else if (*action == "selectall") {
        web_contents->SelectAll();
      } else {
        *error = "Unsupported edit-command action: " + *action;
        return false;
      }
      return true;
    }
    if (command == "set-visual-zoom-limits") {
      return ipc::SetElectronVisualZoomLimits(web_contents, arguments, error);
    }
    if (command == "get-zoom-level" || command == "set-zoom-level") {
      return ipc::CallElectronPageZoom(web_contents, command, arguments, result, error);
    }
    if (command == "get-background-throttling") {
      *result =
          base::Value(entry.web_preferences.FindBool("backgroundThrottling")
                          .value_or(true));
      return true;
    }
    if (command == "set-background-throttling") {
      const auto allowed =
          options ? options->FindBool("allowed") : std::nullopt;
      if (!allowed) {
        *error = "set-background-throttling expects a boolean allowed";
        return false;
      }
      entry.web_preferences.Set("backgroundThrottling", *allowed);
      web_contents->OnWebPreferencesChanged();
      ApplyBackgroundThrottling(window_id);
      return true;
    }
    if (command == "set-web-preferences") {
      if (!options) {
        *error = "set-web-preferences expects an object";
        return false;
      }
      for (const char* key : {"webSecurity", "allowRunningInsecureContent",
                              "backgroundThrottling"}) {
        if (const base::Value* value = options->Find(key);
            value && !value->is_bool()) {
          *error = std::string("set-web-preferences expects a boolean ") + key;
          return false;
        }
      }
      auto normalized =
          xenon::XenonManager::GetInstance()->NormalizeElectronWebPreferences(
              entry.container_id, *options);
      if (!normalized.has_value()) {
        *error = normalized.error();
        return false;
      }
      entry.web_preferences = std::move(*normalized);
      web_contents->OnWebPreferencesChanged();
      ApplyBackgroundThrottling(window_id);
      return true;
    }
    if (command == "get-os-process-id") {
      const auto& process =
          web_contents->GetPrimaryMainFrame()->GetProcess()->GetProcess();
      *result =
          base::Value(process.IsValid() ? static_cast<int>(process.Pid()) : 0);
      return true;
    }
    if (command == "set-user-agent") {
      const std::string* value =
          options ? options->FindString("value") : nullptr;
      if (!value) {
        *error = "set-user-agent expects a string value";
        return false;
      }
      UpdateUserAgent(window_id, web_contents, *value);
      return true;
    }
    if (!entry.user_agent_update_pending) {
      entry.user_agent =
          web_contents->GetUserAgentOverride().ua_string_override;
    }
    *result =
        base::Value(entry.user_agent.empty() ? embedder_support::GetUserAgent()
                                             : entry.user_agent);
    return true;
  }

  if (command == "execute-javascript") {
    // RenderFrameHost::ExecuteJavaScript is restricted to privileged WebUI
    // URLs and CHECKs on ordinary file/https application pages. Evaluation
    // belongs to the owned document's asynchronous renderer endpoint.
    *error = "ERR_NOT_SUPPORTED: executeJavaScript requires the asynchronous "
             "document endpoint";
    return false;
  }

  if (command == "close") {
    RequestClose(window_id);
    return true;
  }
  if (command == "destroy") {
    Close(window_id);
    return true;
  }
  if (command == "set-minimum-size" || command == "get-minimum-size") {
    if (command == "set-minimum-size") {
      const auto read_dimension =
          [options](const char* key) -> std::optional<int> {
        if (!options) {
          return std::nullopt;
        }
        const base::Value* value = options->Find(key);
        if (!value || !value->is_int()) {
          return std::nullopt;
        }
        return std::max(0, value->GetInt());
      };
      const auto width = read_dimension("width");
      const auto height = read_dimension("height");
      if (!width || !height) {
        *error = "set-minimum-size expects integer width and height";
        return false;
      }
      // Electron treats (0, 0) as an unspecified constraint, not a reset.
      if (*width || *height) {
        const gfx::Size minimum_size(*width, *height);
        const gfx::Rect visible_bounds = GetVisibleWindowBoundsInScreen(widget);
        const gfx::Rect constraint_bounds =
            widget->ShouldUseNativeFrame()
                ? widget->GetClientAreaBoundsInScreen()
                : widget->GetWindowBoundsInScreen();
        // Account for native frame insets using the existing DIP geometry.
        // Views converts client constraints for native frames on each platform.
        const gfx::Size client_minimum(
            *width ? std::max(0, static_cast<int>(base::ClampSub(
                                     *width, visible_bounds.width() -
                                                 constraint_bounds.width())))
                   : 0,
            *height ? std::max(0, static_cast<int>(base::ClampSub(
                                      *height, visible_bounds.height() -
                                                   constraint_bounds.height())))
                    : 0);
        if (!XenonWebDialog::SetHostedMinimumSize(widget, client_minimum)) {
          *error = "BrowserWindow size constraints are unavailable";
          return false;
        }
        entry.minimum_size = minimum_size;
      }
    }
    base::DictValue size;
    size.Set("width", entry.minimum_size.width());
    size.Set("height", entry.minimum_size.height());
    *result = base::Value(std::move(size));
    return true;
  }
  if (command == "set-bounds") {
    if (!options) {
      *error = "set-bounds expects an object";
      return false;
    }
    gfx::Rect bounds = GetVisibleWindowBoundsInScreen(widget);
    if (std::optional<int> value = FindInteger(*options, "x")) {
      bounds.set_x(*value);
    }
    if (std::optional<int> value = FindInteger(*options, "y")) {
      bounds.set_y(*value);
    }
    if (std::optional<int> value = FindInteger(*options, "width")) {
      bounds.set_width(std::max(1, *value));
    }
    if (std::optional<int> value = FindInteger(*options, "height")) {
      bounds.set_height(std::max(1, *value));
    }
    gfx::Size size = bounds.size();
    size.SetToMax(entry.minimum_size);
    bounds.set_size(size);
    SetVisibleWindowBounds(widget, bounds);
    *result = BoundsToValue(GetVisibleWindowBoundsInScreen(widget));
    return true;
  }
  if (command == "get-bounds") {
    *result = BoundsToValue(GetVisibleWindowBoundsInScreen(widget));
    return true;
  }
  if (command == "get-normal-bounds") {
    *result = BoundsToValue(entry.normal_bounds.IsEmpty()
                                ? GetVisibleWindowBoundsInScreen(widget)
                                : entry.normal_bounds);
    return true;
  }
  if (command == "show") {
    widget->Show();
#if BUILDFLAG(IS_WIN)
    if (widget = FindWidget(window_id); widget) {
      if (HWND hwnd = views::HWNDForWidget(widget)) {
        ::ShowWindow(hwnd, SW_SHOW);
      }
    }
#endif
    UpdateContentsVisibility(window_id);
    return true;
  }
  if (command == "show-inactive") {
    widget->ShowInactive();
#if BUILDFLAG(IS_WIN)
    if (widget = FindWidget(window_id); widget) {
      if (HWND hwnd = views::HWNDForWidget(widget)) {
        ::ShowWindow(hwnd, SW_SHOWNA);
      }
    }
#endif
    UpdateContentsVisibility(window_id);
    return true;
  }
  if (command == "hide") {
    entry.initial_paint_pending = false;
    widget->Hide();
#if BUILDFLAG(IS_WIN)
    if (widget = FindWidget(window_id); widget) {
      if (HWND hwnd = views::HWNDForWidget(widget)) {
        ::ShowWindow(hwnd, SW_HIDE);
      }
    }
#endif
    UpdateContentsVisibility(window_id);
    return true;
  }
  if (command == "is-visible") {
    *result = base::Value(widget->IsVisible());
    return true;
  }
  if (command == "focus") {
    widget->Activate();
#if BUILDFLAG(IS_WIN)
    if (HWND hwnd = views::HWNDForWidget(widget)) {
      ::SetForegroundWindow(hwnd);
    }
#endif
    return true;
  }
  if (command == "blur") {
    widget->Deactivate();
    return true;
  }
  if (command == "is-focused") {
    *result = base::Value(widget->IsActive());
    return true;
  }
  if (command == "minimize") {
    entry.initial_paint_pending = false;
    // An owned overlay is hidden automatically when its owner is minimized.
    // Minimizing both HWNDs independently can destroy or detach a layered
    // owned window on Windows; Electron treats the pair as one window here.
    if (entry.sync_bounds_with_parent) {
      if (views::Widget* parent = FindWidget(entry.parent_id)) {
        parent->Minimize();
        return true;
      }
    }
    widget->Minimize();
    return true;
  }
  if (command == "maximize") {
    widget->Maximize();
    return true;
  }
  if (command == "restore" || command == "unmaximize") {
    if (entry.sync_bounds_with_parent) {
      if (views::Widget* parent = FindWidget(entry.parent_id);
          parent && parent->IsMinimized()) {
        parent->Restore();
        return true;
      }
    }
    widget->Restore();
    return true;
  }
  if (command == "is-minimized") {
    if (entry.sync_bounds_with_parent) {
      if (views::Widget* parent = FindWidget(entry.parent_id)) {
        *result = base::Value(parent->IsMinimized());
        return true;
      }
    }
    *result = base::Value(widget->IsMinimized());
    return true;
  }
  if (command == "is-maximized") {
    *result = base::Value(widget->IsMaximized());
    return true;
  }
  if (command == "set-fullscreen") {
    const bool fullscreen =
        options && options->FindBool("value").value_or(false);
    widget->SetFullscreen(fullscreen);
    return true;
  }
  if (command == "is-fullscreen") {
    *result = base::Value(widget->IsFullscreen());
    return true;
  }
  if (command == "center") {
    widget->CenterWindow(widget->GetWindowBoundsInScreen().size());
    return true;
  }
  if (command == "set-title") {
    const std::string* title = options ? options->FindString("title") : nullptr;
    if (!title) {
      *error = "set-title expects title";
      return false;
    }
    if (!XenonWebDialog::SetHostedContentTitle(widget,
                                               base::UTF8ToUTF16(*title))) {
      *error = "BrowserWindow title delegate is unavailable";
      return false;
    }
    return true;
  }
  if (command == "set-background-color") {
    const std::string* color = options ? options->FindString("color") : nullptr;
    if (!color) {
      *error = "set-background-color expects a color string";
      return false;
    }
    std::string css_color = *color;
    // Electron uses alpha-first hexadecimal colors; the CSS parser expects
    // alpha last. Other supported CSS formats can pass through unchanged.
    if (css_color.starts_with('#')) {
      if (css_color.size() == 5) {
        css_color = "#" + color->substr(2) + color->substr(1, 1);
      } else if (css_color.size() == 9) {
        css_color = "#" + color->substr(3) + color->substr(1, 2);
      }
    }
    SkColor background = SK_ColorTRANSPARENT;
    if (css_color != "transparent" &&
        !content::ParseCssColorString(css_color, &background)) {
      *error = "Invalid BrowserWindow background color";
      return false;
    }
    if (!XenonWebDialog::SetHostedContentBackgroundColor(widget, background)) {
      *error = "BrowserWindow WebContents is unavailable";
      return false;
    }
    return true;
  }
  if (command == "set-opacity") {
    const base::Value* opacity = options ? options->Find("value") : nullptr;
    if (!opacity || (!opacity->is_double() && !opacity->is_int())) {
      *error = "set-opacity expects a number";
      return false;
    }
    const double value = opacity->is_double() ? opacity->GetDouble()
                                               : opacity->GetInt();
    widget->SetOpacity(static_cast<float>(std::clamp(value, 0.0, 1.0)));
    return true;
  }
  if (command == "set-has-shadow" || command == "has-shadow") {
#if BUILDFLAG(IS_MAC)
    if (command == "set-has-shadow") {
      const auto value = options ? options->FindBool("value") : std::nullopt;
      if (!value) {
        *error = "set-has-shadow expects a boolean value";
        return false;
      }
      return SetMacWindowShadow(widget, *value, error);
    }
    bool enabled = false;
    if (!GetMacWindowShadow(widget, &enabled, error)) {
      return false;
    }
    *result = base::Value(enabled);
    return true;
#else
    *error = "ERR_NOT_SUPPORTED: native BrowserWindow shadow control is unavailable";
    return false;
#endif
  }
  if (command == "set-window-button-visibility") {
#if BUILDFLAG(IS_MAC)
    const auto visible = options ? options->FindBool("visible") : std::nullopt;
    if (!visible) {
      *error = "set-window-button-visibility expects a boolean visible";
      return false;
    }
    return SetMacWindowButtonVisibility(widget, *visible, error);
#else
    *error = "ERR_NOT_SUPPORTED: native window button visibility requires macOS";
    return false;
#endif
  }
  if (command == "set-parent-window") {
    const std::optional<int> parent_id =
        options ? options->FindInt("parentId") : std::nullopt;
    if (!parent_id || *parent_id < 0) {
      *error = "set-parent-window expects a valid parentId";
      return false;
    }
    // Desktop widgets retain their own platform window when reparented. The
    // non-desktop Aura implementation reparents the view hierarchy instead,
    // which is not Electron's top-level owner/transient relationship.
    if (!widget->is_top_level() || !widget->GetIsDesktopWidget()) {
      *error =
          "ERR_NOT_SUPPORTED: BrowserWindow parenting requires desktop "
          "widgets";
      return false;
    }
    views::Widget* parent_widget = nullptr;
    if (*parent_id > 0) {
      const auto parent = windows_.find(*parent_id);
      if (parent == windows_.end() || !parent->second.widget ||
          parent->second.container_id != entry.container_id) {
        *error = "BrowserWindow parent is unavailable";
        return false;
      }
      for (int id = *parent_id; id > 0;) {
        if (id == window_id) {
          *error = "BrowserWindow parent cycle";
          return false;
        }
        auto ancestor = windows_.find(id);
        id = ancestor == windows_.end() ? 0 : ancestor->second.parent_id;
      }
      parent_widget = parent->second.widget;
      if (!parent_widget->is_top_level() ||
          !parent_widget->GetIsDesktopWidget()) {
        *error =
            "ERR_NOT_SUPPORTED: BrowserWindow parent must be a desktop "
            "widget";
        return false;
      }
    }
    // Reuse-window clients routinely repeat null -> null. Reparent only when
    // Views' actual owner changes, preserving native ownership and focus state.
    if (widget->parent() != parent_widget) {
      widget->Reparent(parent_widget);
    }
    // Reparent notifies the widget hierarchy; callbacks can destroy a window.
    auto updated = windows_.find(window_id);
    if (updated == windows_.end() || !updated->second.widget) {
      *error = "BrowserWindow was destroyed while changing its parent";
      return false;
    }
    if (updated->second.parent_id != *parent_id) {
      updated->second.sync_bounds_with_parent = false;
    }
    updated->second.parent_id = *parent_id;
    // Ordinary owner changes do not opt into pairing. Explicit declarations
    // are re-evaluated against the current document and the new parent.
    updated->second.legacy_parent_pairing =
        updated->second.legacy_parent_pairing && *parent_id > 0;
    UpdateWindowPairing(window_id);
    return true;
  }
  if (command == "move-top") {
    widget->StackAtTop();
    return true;
  }
  if (command == "is-always-on-top") {
    *result = base::Value(widget->GetZOrderLevel() != ui::ZOrderLevel::kNormal);
    return true;
  }
  if (command == "set-progress-bar") {
    *error =
        "ERR_NOT_SUPPORTED: BrowserWindow taskbar progress has no "
        "cross-platform Widget implementation";
    return false;
  }
  if (command == "set-always-on-top") {
    const bool value = options && options->FindBool("value").value_or(false);
    widget->SetZOrderLevel(value ? ui::ZOrderLevel::kFloatingWindow
                                 : ui::ZOrderLevel::kNormal);
    return true;
  }
#if BUILDFLAG(IS_WIN)
  HWND hwnd = views::HWNDForWidget(widget);
  if (command == "set-enabled") {
    const bool value = options && options->FindBool("value").value_or(false);
    if (hwnd) {
      ::EnableWindow(hwnd, value);
    }
    return true;
  }
  if (command == "is-enabled") {
    *result = base::Value(hwnd && ::IsWindowEnabled(hwnd));
    return true;
  }
  if (command == "set-shape") {
    entry.shape_rects.clear();
    const base::Value* rects_val = options ? options->Find("rects") : nullptr;
    if (!rects_val || !rects_val->is_list() || rects_val->GetList().empty()) {
      if (hwnd) {
        ::SetWindowRgn(hwnd, nullptr, TRUE);
      }
      return true;
    }
    const auto& rects = rects_val->GetList();
    HRGN total_rgn = nullptr;
    float scale = 1.0f;
    if (hwnd) {
      scale = display::win::GetScreenWin()->GetScaleFactorForHWND(hwnd);
      if (scale <= 0.0f) {
        scale = 1.0f;
      }
    }
    for (const auto& rect_val : rects) {
      if (!rect_val.is_dict()) {
        continue;
      }
      const auto& d = rect_val.GetDict();
      int dip_x = d.FindInt("x").value_or(0);
      int dip_y = d.FindInt("y").value_or(0);
      int dip_w = d.FindInt("width").value_or(0);
      int dip_h = d.FindInt("height").value_or(0);
      if (dip_w <= 0 || dip_h <= 0) {
        continue;
      }
      entry.shape_rects.emplace_back(dip_x, dip_y, dip_w, dip_h);

      int px_x = static_cast<int>(std::round(dip_x * scale));
      int px_y = static_cast<int>(std::round(dip_y * scale));
      int px_w = static_cast<int>(std::round(dip_w * scale));
      int px_h = static_cast<int>(std::round(dip_h * scale));

      HRGN rect_rgn =
          ::CreateRectRgn(px_x, px_y, px_x + px_w, px_y + px_h);
      if (!rect_rgn) {
        continue;
      }
      if (!total_rgn) {
        total_rgn = rect_rgn;
      } else {
        ::CombineRgn(total_rgn, total_rgn, rect_rgn, RGN_OR);
        ::DeleteObject(rect_rgn);
      }
    }
    if (!total_rgn) {
      if (hwnd) {
        ::SetWindowRgn(hwnd, nullptr, TRUE);
      }
      return true;
    }
    if (!hwnd || !::SetWindowRgn(hwnd, total_rgn, TRUE)) {
      ::DeleteObject(total_rgn);
    }
    return true;
  }
  if (command == "set-ignore-mouse-events") {
    const bool value = options && options->FindBool("value").value_or(false);
    entry.ignore_mouse_events = value;
    if (hwnd) {
      LONG_PTR style = ::GetWindowLongPtr(hwnd, GWL_EXSTYLE);
      style = value ? style | WS_EX_TRANSPARENT : style & ~WS_EX_TRANSPARENT;
      ::SetWindowLongPtr(hwnd, GWL_EXSTYLE, style);
    }
    return true;
  }
  if (command == "hook-window-message" ||
      command == "unhook-window-message") {
    const std::optional<int> message =
        options ? FindInteger(*options, "message") : std::nullopt;
    if (!message || *message < 0) {
      *error = command + " expects a message number";
      return false;
    }
    if (command == "hook-window-message") {
      entry.hooked_messages.insert(static_cast<uint32_t>(*message));
    } else {
      entry.hooked_messages.erase(static_cast<uint32_t>(*message));
    }
    return true;
  }
#endif
  if (command == "popup-menu") {
    if (!options) {
      *error = "popup-menu expects an object";
      return false;
    }
    const base::ListValue* items = options->FindList("items");
    if (!items) {
      *error = "popup-menu expects items";
      return false;
    }
    const std::optional<int> x = FindInteger(*options, "x");
    const std::optional<int> y = FindInteger(*options, "y");
    gfx::Point screen_anchor;
    if (x.has_value() && y.has_value()) {
      // Electron `Menu.popup({x, y})` is window-relative DIP.
      const gfx::Rect bounds = GetVisibleWindowBoundsInScreen(widget);
      screen_anchor = gfx::Point(bounds.x() + *x, bounds.y() + *y);
    } else if (display::Screen* screen = display::Screen::Get()) {
      // `views::MenuRunner` anchors in screen DIP, same as BrowserWidget.
      screen_anchor = screen->GetCursorScreenPoint();
    } else {
      screen_anchor = GetVisibleWindowBoundsInScreen(widget).origin();
    }
    // Do not run the menu inside this sync Mojo call. Utility is blocked on
    // the reply and cannot receive native-menu-command / native-menu-closed.
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(&XenonElectronWindowHost::ShowPopupMenu,
                       base::Unretained(this), window_id, items->Clone(),
                       screen_anchor));
    return true;
  }
  *error = "Unsupported Electron BrowserWindow command: " + command;
  return false;
}

int32_t XenonElectronWindowHost::FindWindowIdForWebContents(
    content::WebContents* web_contents) const {
  if (!web_contents) {
    return 0;
  }
  // Inner contents must never inherit the owner's BrowserWindow identity
  // through the native-window fallback below.
  if (ipc::XenonElectronGuest::FromWebContents(web_contents)) {
    return 0;
  }
  const gfx::NativeWindow top_level = web_contents->GetTopLevelNativeWindow();
  for (const auto& [id, entry] : windows_) {
    if (!entry.widget) {
      continue;
    }
    auto* dialog_view =
        static_cast<views::WebDialogView*>(entry.widget->widget_delegate());
    if (dialog_view && dialog_view->web_contents() == web_contents) {
      return id;
    }
    // Fallback: WebDialogView::web_contents() can lag during first bind.
    if (top_level && entry.widget->GetNativeWindow() == top_level) {
      return id;
    }
  }
  return 0;
}

std::string XenonElectronWindowHost::GetContainerIdForWebContents(
    content::WebContents* web_contents) const {
  const int32_t window_id = FindWindowIdForWebContents(web_contents);
  const auto it = windows_.find(window_id);
  return it == windows_.end() ? std::string() : it->second.container_id;
}

const base::DictValue* XenonElectronWindowHost::GetWebPreferencesForWebContents(
    content::WebContents* web_contents) const {
  const auto it = windows_.find(FindWindowIdForWebContents(web_contents));
  return it == windows_.end() ? nullptr : &it->second.web_preferences;
}

bool XenonElectronWindowHost::GetOwnedPlaybackTarget(
    const std::string& container_id,
    int32_t window_id,
    views::Widget** widget,
    content::WebContents** web_contents,
    std::string* error) const {
  return GetOwnedWindowTarget(container_id, window_id, widget, web_contents, error);
}

bool XenonElectronWindowHost::GetOwnedWindowTarget(
    const std::string& container_id,
    int32_t window_id,
    views::Widget** widget,
    content::WebContents** web_contents,
    std::string* error) const {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (widget) {
    *widget = nullptr;
  }
  if (web_contents) {
    *web_contents = nullptr;
  }
  auto fail = [error](const char* message) {
    if (error) {
      *error = message;
    }
    return false;
  };
  if (!widget || !web_contents) {
    return fail("Window target output parameters are required");
  }
  const auto it = windows_.find(window_id);
  if (container_id.empty() || it == windows_.end() ||
      it->second.container_id != container_id) {
    return fail("Window target is not owned by this container");
  }
  if (shutting_down_ || closing_containers_.contains(container_id) ||
      it->second.close_prepared) {
    return fail("Window target is closing");
  }
  if (!it->second.widget || !it->second.web_contents_observer) {
    return fail("Window target is unavailable");
  }
  auto* contents = it->second.web_contents_observer->web_contents();
  if (!contents || contents->IsBeingDestroyed()) {
    return fail("Window target WebContents is unavailable");
  }
  *widget = it->second.widget;
  *web_contents = contents;
  if (error) {
    error->clear();
  }
  return true;
}

void XenonElectronWindowHost::Close(int32_t window_id) {
  views::Widget* widget = FindWidget(window_id);
  LOG(INFO) << "Electron BrowserWindow Close id=" << window_id
            << (widget ? "" : " (unknown window)");
  if (!widget) {
    return;
  }
  windows_.at(window_id).close_authorized = true;
  PrepareForClose(window_id);
  if ((widget = FindWidget(window_id))) {
    widget->Hide();
  }
  // ipcMain has already completed its cancellable close decision and marked
  // BrowserWindow destroyed. Do not ask it again or run a second DOM veto.
  if ((widget = FindWidget(window_id))) {
    widget->CloseNow();
  }
}

void XenonElectronWindowHost::PrepareForClose(int32_t window_id) {
  // Destroying an owner also destroys its native children. Quiesce the whole
  // ownership tree before touching the owner's Widget, including unpaired
  // children whose geometry is independent of their parent.
  std::vector<int32_t> window_ids{window_id};
  std::set<int32_t> visited{window_id};
  for (size_t index = 0; index < window_ids.size(); ++index) {
    const int32_t parent_id = window_ids[index];
    for (auto& [id, entry] : windows_) {
      if (entry.parent_id == parent_id && visited.insert(id).second) {
        window_ids.push_back(id);
      }
    }
  }
  for (int32_t id : window_ids) {
    if (auto it = windows_.find(id); it != windows_.end()) {
      it->second.web_preferences.Set("backgroundThrottling", true);
    }
  }
  for (auto id = window_ids.rbegin(); id != window_ids.rend(); ++id) {
    auto it = windows_.find(*id);
    if (it == windows_.end() || it->second.close_prepared) {
      continue;
    }
    it->second.close_prepared = true;
    ApplyKeyboardFilter(*id, true);
    it = windows_.find(*id);
    if (it == windows_.end()) {
      continue;
    }
#if BUILDFLAG(IS_MAC)
    // Detach the SDK's local NSView before hiding or destroying its owner.
    XenonMacPlayerHost::GetInstance()->CloseWindow(*id);
    // Native media callbacks may reenter the window host during shutdown.
    it = windows_.find(*id);
    if (it == windows_.end()) {
      continue;
    }
#endif
    base::WeakPtr<content::WebContents> contents;
    if (it->second.web_contents_observer) {
      if (auto* observed = it->second.web_contents_observer->web_contents()) {
        contents = observed->GetWeakPtr();
      }
    }
    if (contents && !contents->IsBeingDestroyed()) {
      auto prefs = contents->GetOrCreateWebPreferences();
      prefs.background_throttling = true;
      contents->SetWebPreferences(prefs);
      // Include inactive pages, and snapshot frame IDs because restoring
      // native view visibility can run a nested Windows message loop.
      std::vector<content::GlobalRenderFrameHostId> frames;
      contents->ForEachRenderFrameHost(
          [&frames](content::RenderFrameHost* frame) {
            frames.push_back(frame->GetGlobalId());
          });
      for (const auto& frame_id : frames) {
        if (auto* frame = content::RenderFrameHost::FromID(frame_id)) {
          frame->GetRenderWidgetHost()->SetBackgroundThrottling(true);
        }
      }
      if (contents && !contents->IsBeingDestroyed()) {
        contents->WasHidden();
      }
    }
    // Re-find the Widget after the native-view callbacks above.
    if (auto* widget = FindWidget(*id)) {
      if (auto* compositor = widget->GetCompositor()) {
        compositor->SetBackgroundThrottling(true);
      }
    }
  }
}

bool XenonElectronWindowHost::RequestClose(int32_t window_id) {
  const auto it = windows_.find(window_id);
  if (it == windows_.end() || it->second.close_authorized || shutting_down_ ||
      browser_shutdown::IsTryingToQuit() ||
      closing_containers_.contains(it->second.container_id)) {
    return true;
  }
  NotifyEvent(window_id, "close-requested", base::Value());
  return false;
}

void XenonElectronWindowHost::CloseForContainer(
    const std::string& container_id) {
  if (!closing_containers_.insert(container_id).second) {
    return;
  }
  pending_activate_containers_.erase(container_id);
  app_user_model_ids_.erase(container_id);

  // An asynchronous Close() leaves the old entry available to a sidebar
  // retry. Destroy its WebContents and remove the entry before a fresh main
  // can create windows. Closing an owner can also remove its owned windows,
  // so do not retain iterators or widget pointers across CloseNow().
  for (;;) {
    auto it = std::find_if(windows_.begin(), windows_.end(),
                           [&container_id](const auto& item) {
                             return item.second.container_id == container_id;
                           });
    if (it == windows_.end()) {
      break;
    }
    views::Widget* widget = it->second.widget;
    if (!widget) {
      windows_.erase(it);
      continue;
    }
    Close(it->first);
  }
  closing_containers_.erase(container_id);
}

void XenonElectronWindowHost::ShutdownForProcessExit() {
  if (shutting_down_) {
    return;
  }
  shutting_down_ = true;

  // Widget::Close() is asynchronous and can leave its WebContents alive until
  // after Profile teardown. CloseNow() synchronously invokes
  // OnWidgetDestroying(), which removes the corresponding map entry. Re-read
  // begin() after each close because destroying an owner can also destroy its
  // owned BrowserWindows.
  while (!windows_.empty()) {
    auto it = windows_.begin();
    views::Widget* widget = it->second.widget;
    if (!widget) {
      windows_.erase(it);
      continue;
    }
    Close(it->first);
  }
}

void XenonElectronWindowHost::NotifyEvent(int32_t window_id,
                                          const std::string& event_name,
                                          base::Value arguments) {
  if (shutting_down_ || browser_shutdown::IsTryingToQuit()) {
    return;
  }
  auto it = windows_.find(window_id);
  if (it == windows_.end() ||
      closing_containers_.contains(it->second.container_id)) {
    return;
  }
  XenonManager::GetInstance()->DispatchElectronWindowEvent(
      window_id, event_name, std::move(arguments));
}

void XenonElectronWindowHost::UpdateWindowPairing(int32_t window_id) {
  auto entry = windows_.find(window_id);
  if (entry == windows_.end() || !entry->second.widget) {
    return;
  }
  const int32_t parent_id = entry->second.parent_id;
  const auto parent = windows_.find(parent_id);
  const bool valid_parent =
      parent_id != window_id && parent != windows_.end() &&
      parent->second.widget &&
      parent->second.container_id == entry->second.container_id;
  const bool enabled =
      valid_parent &&
      (entry->second.legacy_parent_pairing ||
       XenonManager::GetInstance()->ShouldPairElectronWindowWithParent(
           entry->second.container_id, GURL(entry->second.committed_url)));
  const bool was_enabled = entry->second.sync_bounds_with_parent;
  entry->second.sync_bounds_with_parent = enabled;
  if (enabled && !was_enabled) {
    // The parent establishes the initial state and geometry. Reacquire both
    // entries because state changes can synchronously notify window observers.
    SynchronizeOverlayShowState(parent_id);
    entry = windows_.find(window_id);
    const auto live_parent = windows_.find(parent_id);
    if (entry != windows_.end() && entry->second.sync_bounds_with_parent &&
        entry->second.parent_id == parent_id && live_parent != windows_.end() &&
        live_parent->second.widget) {
      SynchronizeOverlayBounds(parent_id, GetVisibleWindowBoundsInScreen(
                                              live_parent->second.widget));
    }
  }
}

std::vector<int32_t> XenonElectronWindowHost::GetPairedWindowIds(
    int32_t source_id) const {
  const auto source = windows_.find(source_id);
  if (source == windows_.end() || !source->second.widget) {
    return {};
  }
  std::set<int32_t> visited{source_id};
  std::vector<int32_t> group{source_id};
  const auto add_window = [&](int32_t id) {
    const auto candidate = windows_.find(id);
    if (candidate != windows_.end() && candidate->second.widget &&
        candidate->second.container_id == source->second.container_id &&
        visited.insert(id).second) {
      group.push_back(id);
    }
  };
  for (size_t index = 0; index < group.size(); ++index) {
    const int32_t current_id = group[index];
    const auto current = windows_.find(current_id);
    if (current->second.sync_bounds_with_parent) {
      add_window(current->second.parent_id);
    }
    for (const auto& [id, candidate] : windows_) {
      if (candidate.sync_bounds_with_parent &&
          candidate.parent_id == current_id) {
        add_window(id);
      }
    }
  }
  group.erase(group.begin());
  return group;
}

void XenonElectronWindowHost::SynchronizeOverlayBounds(
    int32_t source_id,
    const gfx::Rect& bounds) {
  if (synchronizing_overlay_bounds_) {
    return;
  }
  auto source = windows_.find(source_id);
  if (source == windows_.end() || !source->second.widget) {
    return;
  }
  views::Widget* source_widget = source->second.widget;
  if (source_widget->IsMinimized() || source_widget->IsMaximized() ||
      source_widget->IsFullscreen()) {
    // Show-state transitions publish intermediate/off-screen bounds (for
    // example Windows' -32000 minimized placement). Let each Widget preserve
    // its native normal placement; show-state synchronization below handles
    // maximize, restore, minimize, and fullscreen as discrete operations.
    return;
  }
  const gfx::Rect visible_bounds =
      GetVisibleWindowBoundsInScreen(source_widget);
  const gfx::Rect& synchronized_bounds =
      visible_bounds.IsEmpty() ? bounds : visible_bounds;

  base::AutoReset<bool> synchronizing(&synchronizing_overlay_bounds_, true);
  for (int32_t id : GetPairedWindowIds(source_id)) {
    views::Widget* target = FindWidget(id);
    if (!target || target->IsMinimized() || target->IsMaximized() ||
        target->IsFullscreen() ||
        GetVisibleWindowBoundsInScreen(target) == synchronized_bounds) {
      continue;
    }
    SetVisibleWindowBounds(target, synchronized_bounds);
  }
}

void XenonElectronWindowHost::ShowPopupMenu(int32_t window_id,
                                            base::ListValue items,
                                            gfx::Point screen_anchor) {
  auto it = windows_.find(window_id);
  if (it == windows_.end() || !it->second.widget || items.empty()) {
    return;
  }
  popup_menu_.reset();
  popup_menu_ = std::make_unique<PopupMenuSession>(this, window_id);
  popup_menu_->BuildAndRun(it->second.widget, items, screen_anchor);
}

void XenonElectronWindowHost::OnPopupMenuClosed(PopupMenuSession* session) {
  if (!session) {
    return;
  }
  NotifyEvent(session->window_id(), "native-menu-closed", base::Value());
  if (popup_menu_.get() == session) {
    content::GetUIThreadTaskRunner({})->DeleteSoon(FROM_HERE,
                                                   popup_menu_.release());
  }
}

void XenonElectronWindowHost::SynchronizeOverlayShowState(int32_t source_id) {
  if (synchronizing_overlay_show_state_) {
    return;
  }
  auto source = windows_.find(source_id);
  if (source == windows_.end() || !source->second.widget) {
    return;
  }

  const std::vector<int32_t> targets = GetPairedWindowIds(source_id);
  if (targets.empty()) {
    return;
  }

  views::Widget* source_widget = source->second.widget;
  // Windows automatically hides owned overlays with a minimized owner. Do
  // not independently minimize the layered child: it must retain its HWND
  // and become visible again when the owner restores.
  if (source_widget->IsMinimized() && !source->second.sync_bounds_with_parent) {
    return;
  }
  base::AutoReset<bool> synchronizing(&synchronizing_overlay_show_state_, true);
  const bool fullscreen = source_widget->IsFullscreen();
  const bool minimized = source_widget->IsMinimized();
  const bool maximized = source_widget->IsMaximized();
  for (int32_t id : targets) {
    views::Widget* target = FindWidget(id);
    if (!target) {
      continue;
    }
    if (fullscreen) {
      if (!target->IsFullscreen()) {
        target->SetFullscreen(true);
      }
    } else if (target->IsFullscreen()) {
      target->SetFullscreen(false);
    }

    target = FindWidget(id);
    if (!target) {
      continue;
    }
    if (minimized) {
      if (!target->IsMinimized()) {
        target->Minimize();
      }
    } else if (maximized) {
      if (!target->IsMaximized()) {
        target->Maximize();
      }
    } else if (target->IsMinimized() || target->IsMaximized()) {
      target->Restore();
    }
  }
}

void XenonElectronWindowHost::OnWidgetActivationChanged(views::Widget* widget,
                                                         bool active) {
  auto it = FindEntry(widget);
  if (it != windows_.end()) {
    NotifyEvent(it->first, active ? "focus" : "blur", base::Value());
  }
}

// static
base::DictValue XenonElectronWindowHost::BoundsChangeMetadata(
    const BoundsChange& change) {
  return base::DictValue()
      .Set("revision", static_cast<double>(change.revision))
      .Set("moved", change.before.origin() != change.after.origin())
      .Set("resized", change.before.size() != change.after.size());
}

void XenonElectronWindowHost::RecordBoundsChange(int32_t window_id,
                                                 const gfx::Rect& bounds) {
  auto it = windows_.find(window_id);
  if (it == windows_.end() || it->second.bounds == bounds) {
    return;
  }
  Entry& entry = it->second;
  // Revisions travel as JavaScript numbers. Never silently lose ordering if
  // an exceptionally long-lived window exhausts the safe integer range.
  CHECK_LT(entry.bounds_revision, uint64_t{9007199254740991});
  BoundsChange change{window_id, ++entry.bounds_revision, entry.bounds, bounds};
  entry.bounds = bounds;
  if (entry.initializing_bounds) {
    return;
  }
  // A call reply is delivered only to its originating application's ipcMain.
  // Native reentrancy can also move another application's window; preserve
  // that window's ordinary asynchronous event route instead of capturing it.
  if (bounds_transaction_ && bounds_transaction_container_ &&
      entry.container_id == *bounds_transaction_container_) {
    auto previous =
        std::find_if(bounds_transaction_->begin(), bounds_transaction_->end(),
                     [window_id](const BoundsChange& pending) {
                       return pending.window_id == window_id;
                     });
    if (previous == bounds_transaction_->end()) {
      bounds_transaction_->push_back(std::move(change));
    } else {
      // DWM/DPI corrections may temporarily change the same window more than
      // once. Report the completed call's geometry, preserving its first
      // bounds.
      previous->after = change.after;
      previous->revision = change.revision;
    }
    return;
  }
  DispatchBoundsChange(change);
}

void XenonElectronWindowHost::DispatchBoundsChange(const BoundsChange& change) {
  if (!FindWidget(change.window_id)) {
    return;
  }
  auto details = BoundsToValue(change.after).TakeDict();
  details.Merge(BoundsChangeMetadata(change));
  NotifyEvent(change.window_id, "bounds-changed",
              base::Value(std::move(details)));
}

base::Value XenonElectronWindowHost::MakeWindowCallReply(
    int32_t window_id,
    base::Value value,
    const std::vector<BoundsChange>& changes) const {
  base::ListValue notifications;
  for (const auto& change : changes) {
    if (!FindWidget(change.window_id)) {
      continue;
    }
    auto notification = BoundsChangeMetadata(change);
    notification.Set("windowId", change.window_id);
    notification.Set("bounds", BoundsToValue(change.after));
    notifications.Append(std::move(notification));
  }
  auto reply = base::DictValue()
                   .Set("__xenonWindowCall", true)
                   .Set("value", std::move(value))
                   .Set("boundsChanges", std::move(notifications));
  const auto source = windows_.find(window_id);
  if (source != windows_.end()) {
    reply.Set("boundsRevision",
              static_cast<double>(source->second.bounds_revision));
  }
  return base::Value(std::move(reply));
}

void XenonElectronWindowHost::OnWidgetBoundsChanged(
    views::Widget* widget,
    const gfx::Rect&) {
  auto it = FindEntry(widget);
  if (it == windows_.end()) {
    return;
  }
#if BUILDFLAG(IS_WIN)
  if (!it->second.has_loaded_url) {
    ResizeNativeHostChildren(widget);
  }
#endif
  const gfx::Rect visible_bounds = GetVisibleWindowBoundsInScreen(widget);
  if (it->second.bounds == visible_bounds) {
    return;
  }
  if (!widget->IsMinimized() && !widget->IsMaximized() &&
      !widget->IsFullscreen()) {
    it->second.normal_bounds = visible_bounds;
  }
  RecordBoundsChange(it->first, visible_bounds);
  SynchronizeOverlayBounds(it->first, visible_bounds);
}

void XenonElectronWindowHost::OnWidgetShowStateChanged(views::Widget* widget) {
  auto it = FindEntry(widget);
  if (it == windows_.end()) {
    return;
  }
  base::DictValue state;
  it->second.minimized = widget->IsMinimized();
  if (it->second.minimized) {
    it->second.initial_paint_pending = false;
  }
  it->second.maximized = widget->IsMaximized();
  it->second.fullscreen = widget->IsFullscreen();
  state.Set("minimized", it->second.minimized);
  state.Set("maximized", it->second.maximized);
  state.Set("fullscreen", it->second.fullscreen);
  const int32_t id = it->first;
  NotifyEvent(id, "state-changed", base::Value(std::move(state)));
  SynchronizeOverlayShowState(id);
  // A minimized native owner may hide its children without changing each
  // child's own show state. Refresh the ownership tree using stable IDs.
  std::vector<int32_t> descendants{id};
  std::set<int32_t> visited{id};
  for (size_t index = 0; index < descendants.size(); ++index) {
    for (const auto& [child_id, child] : windows_) {
      if (child.parent_id == descendants[index] &&
          visited.insert(child_id).second) {
        descendants.push_back(child_id);
      }
    }
  }
  for (const int32_t child_id : descendants) {
    UpdateContentsVisibility(child_id);
  }
}

void XenonElectronWindowHost::OnWidgetVisibilityChanged(views::Widget* widget,
                                                        bool visible) {
  auto it = FindEntry(widget);
  if (it != windows_.end()) {
    const int32_t id = it->first;
    const bool initially_suppressed =
        !it->second.ever_shown && !it->second.paint_when_initially_hidden;
    if (visible) {
      it->second.ever_shown = true;
      it->second.initial_paint_pending = false;
    }
    NotifyEvent(it->first, visible ? "show" : "hide", base::Value());
    if (visible && it->second.has_loaded_url &&
        (pending_activate_ ||
         pending_activate_containers_.contains(it->second.container_id))) {
      pending_activate_ = false;
      pending_activate_containers_.erase(it->second.container_id);
      ActivateEntryWindow(it->first);
    }
    if (visible && initially_suppressed) {
      ApplyBackgroundThrottling(id);
    }
    // This notification can precede Widget::IsVisible() being updated.
    UpdateContentsVisibility(id, visible);
  }
}

void XenonElectronWindowHost::OnNativeWindowMessage(uint64_t hwnd,
                                                    uint32_t message,
                                                    uint64_t w_param,
                                                    int64_t l_param) {
  for (const auto& [id, entry] : windows_) {
    if (entry.hwnd != hwnd) {
      continue;
    }
#if BUILDFLAG(IS_WIN)
    if (entry.frameless && CanResetDwmAppearance(message)) {
      ConfigureFramelessDwmWindow(
          reinterpret_cast<HWND>(static_cast<uintptr_t>(hwnd)),
          entry.transparent && entry.sync_bounds_with_parent);
    }
#endif
    if (!entry.hooked_messages.contains(message)) {
      return;
    }
    base::DictValue args;
    args.Set("message", static_cast<int>(message));
    args.Set("wParam", base::NumberToString(w_param));
    args.Set("lParam", base::NumberToString(l_param));
    NotifyEvent(id, "window-message", base::Value(std::move(args)));
    return;
  }
}

bool XenonElectronWindowHost::HandleNativeNonClientMessage(
    uint64_t hwnd,
    uint32_t message,
    uint64_t,
    int64_t,
    int64_t* result) {
#if BUILDFLAG(IS_WIN)
  if (!result) {
    return false;
  }
  if (message == WM_NCHITTEST) {
    for (const auto& [id, entry] : windows_) {
      if (entry.hwnd == hwnd && entry.ignore_mouse_events) {
        *result = HTTRANSPARENT;
        return true;
      }
    }
  }
  if (message == WM_NCCALCSIZE) {
    for (const auto& [id, entry] : windows_) {
      if (entry.hwnd == hwnd && entry.frameless && !entry.has_loaded_url) {
        // Leave the proposed RECT unchanged: the complete HWND becomes client
        // area. DWM still clips the invisible resize frame and rounded corners.
        *result = 0;
        return true;
      }
    }
  }
#endif
  return false;
}

bool XenonElectronWindowHost::ActivateAll() {
  if (windows_.empty()) {
    pending_activate_ = true;
    LOG(WARNING) << "Electron BrowserWindows not created yet; will show when "
                    "main.js constructs them";
    return false;
  }
  pending_activate_ = false;
  bool activated_host = false;
  for (auto& [id, entry] : windows_) {
    if (entry.widget) {
      entry.widget->Show();
      // Only the first top-level host should take foreground activation.
      if (!activated_host && !entry.sync_bounds_with_parent) {
        entry.widget->Activate();
        activated_host = true;
      }
    }
  }
  return true;
}

bool XenonElectronWindowHost::HasWindowsForContainer(
    const std::string& container_id) const {
  for (const auto& [id, entry] : windows_) {
    if (entry.container_id == container_id && entry.widget) {
      return true;
    }
  }
  return false;
}

bool XenonElectronWindowHost::ActivateForContainer(
    const std::string& container_id) {
  if (container_id.empty()) {
    return ActivateAll();
  }
  const bool has_visible_windows =
      std::any_of(windows_.begin(), windows_.end(),
                  [&container_id](const auto& item) {
                    const Entry& entry = item.second;
                    return entry.container_id == container_id && entry.widget &&
                           !entry.close_authorized && entry.widget->IsVisible();
                  });
  XenonManager::GetInstance()->ActivateElectronIpc(container_id,
                                                 has_visible_windows);
  const int32_t entry_window_id =
      FindEntryWindowForContainer(container_id);
  if (entry_window_id <= 0) {
    pending_activate_containers_.insert(container_id);
    LOG(WARNING) << "Electron entry window for container '" << container_id
                 << "' not shown yet; waiting for the application's window";
    return false;
  }
  pending_activate_containers_.erase(container_id);
  return ActivateEntryWindow(entry_window_id);
}

void XenonElectronWindowHost::OnWidgetDestroying(views::Widget* widget) {
  auto entry = FindEntry(widget);
  if (entry == windows_.end()) {
    return;
  }
  // Native destruction can bypass Close(). Normal closes prepare earlier,
  // before the platform starts destroying any owned children.
  PrepareForClose(entry->first);
  for (auto it = windows_.begin(); it != windows_.end(); ++it) {
    if (it->second.widget == widget) {
#if BUILDFLAG(IS_WIN)
      if (HWND hwnd = views::HWNDForWidget(widget)) {
#if BUILDFLAG(ENABLE_XENON_SERVICE)
        gfx::RenderingWindowManager::GetInstance()
            ->SetNativeChildClippingEnabled(hwnd, false);
#endif
        ::RemoveWindowSubclass(hwnd, ElectronWindowSubclassProc,
                               kElectronWindowSubclassId);
      }
#endif
      if (popup_menu_ && popup_menu_->window_id() == it->first) {
        popup_menu_.reset();
        NotifyEvent(it->first, "native-menu-closed", base::Value());
      }
      NotifyEvent(it->first, "closed", base::Value());
      widget->RemoveObserver(this);
      windows_.erase(it);
      return;
    }
  }
}

void XenonElectronWindowHost::OnWidgetClosing(views::Widget* widget) {
  if (auto entry = FindEntry(widget); entry != windows_.end()) {
    // This notification follows Widget's irreversible close decision and
    // precedes native destruction, including destruction of owned windows.
    PrepareForClose(entry->first);
  }
}

}  // namespace xenon
