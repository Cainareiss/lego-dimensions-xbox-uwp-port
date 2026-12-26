#include <rex/ui/window_uwp.h>

#include <atomic>
#include <cmath>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.ViewManagement.h>

#include <rex/logging.h>
#include <rex/ui/surface_uwp.h>

#include "uwp_main_loop_internal.h"

namespace rex::ui {

namespace {
// The open window whose paints RunMainMessageLoop drives. Written on the UI
// thread, read by RequestPaintImpl on any thread.
std::atomic<WindowUWP*> g_main_loop_window{nullptr};
std::atomic<uint32_t> g_presented_count{0};
std::atomic<uint32_t> g_skipped_count{0};
}  // namespace

namespace uwp_internal {
bool HasPendingPaint() {
  auto* window = g_main_loop_window.load(std::memory_order_acquire);
  return window && window->HasPendingPaintForMainLoop();
}

bool RunPendingPaint() {
  auto* window = g_main_loop_window.load(std::memory_order_acquire);
  return window && window->RunPendingPaintFromMainLoop();
}

void NotePresent(bool presented) {
  (presented ? g_presented_count : g_skipped_count).fetch_add(1, std::memory_order_relaxed);
}

void TakePresentCounts(uint32_t* presented, uint32_t* skipped) {
  *presented = g_presented_count.exchange(0, std::memory_order_relaxed);
  *skipped = g_skipped_count.exchange(0, std::memory_order_relaxed);
}
}  // namespace uwp_internal

std::unique_ptr<Window> Window::Create(WindowedAppContext& context, std::string_view title,
                                      uint32_t width, uint32_t height) {
  return std::make_unique<WindowUWP>(context, title, width, height);
}

WindowUWP::WindowUWP(WindowedAppContext& context, std::string_view title,
                     uint32_t width, uint32_t height)
    : Window(context, title, width, height) {}

WindowUWP::~WindowUWP() {
  WindowUWP* self = this;
  g_main_loop_window.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
  alive_->store(false);
  EnterDestructor();
  RevokeEvents();
}

bool WindowUWP::OpenImpl() {
  using namespace winrt::Windows::UI::Core;
  try {
    window_ = static_cast<UWPWindowedAppContext&>(app_context()).core_window();
    dispatcher_ = window_.Dispatcher();
    display_ = winrt::Windows::Graphics::Display::DisplayInformation::GetForCurrentView();
    dpi_ = uint32_t(std::lround(display_.LogicalDpi()));
    closed_revoker_ = window_.Closed(winrt::auto_revoke,
        [this](auto const&, auto const&) { RequestCloseImpl(); });
    size_revoker_ = window_.SizeChanged(winrt::auto_revoke,
        [this](auto const&, auto const&) { UpdateSize(); });
    dpi_revoker_ = display_.DpiChanged(winrt::auto_revoke, [this](auto const&, auto const&) {
      dpi_ = uint32_t(std::lround(display_.LogicalDpi()));
      WindowDestructionReceiver receiver(this);
      UISetupEvent event(this);
      OnDpiChanged(event, receiver);
      if (!receiver.IsWindowDestroyedOrStateInapplicable()) {
        UpdateSize();
      }
    });
    activated_revoker_ = window_.Activated(winrt::auto_revoke,
        [this](auto const&, WindowActivatedEventArgs const& args) {
          REXLOG_INFO("UWP CoreWindow activation state={}", int(args.WindowActivationState()));
          WindowDestructionReceiver receiver(this);
          OnFocusUpdate(args.WindowActivationState() != CoreWindowActivationState::Deactivated,
                        receiver);
        });
    visibility_revoker_ = window_.VisibilityChanged(winrt::auto_revoke,
        [this](auto const&, VisibilityChangedEventArgs const& args) {
          REXLOG_INFO("UWP CoreWindow visible={}", args.Visible());
          WindowDestructionReceiver receiver(this);
          if (args.Visible()) {
            OnRestored(receiver);
            if (!receiver.IsWindowDestroyedOrStateInapplicable()) {
              RequestPaint();
            }
          } else {
            OnMinimized(receiver);
          }
        });
    key_down_revoker_ = window_.KeyDown(winrt::auto_revoke,
        [this](auto const&, KeyEventArgs const& args) { HandleKey(args, true); });
    key_up_revoker_ = window_.KeyUp(winrt::auto_revoke,
        [this](auto const&, KeyEventArgs const& args) { HandleKey(args, false); });
    ApplyNewTitle();
    ApplyNewFullscreen();
    ApplyNewCursorVisibility(CursorVisibility::kVisible);
    UpdateSize();
    WindowDestructionReceiver receiver(this);
    OnFocusUpdate(true, receiver);
    // The shell may have activated this CoreWindow before the native
    // presenter and swap chain were attached. Activate once more after the
    // view is fully initialized so ApplicationFrameHost drops the package
    // splash and composes the native swap chain.
    window_.Activate();
    REXLOG_INFO("UWP CoreWindow activated after native view initialization");
    REXLOG_INFO("UWP CoreWindow ready: {}x{} at {} DPI",
                GetActualPhysicalWidth(), GetActualPhysicalHeight(), dpi_);
    g_main_loop_window.store(this, std::memory_order_release);
    return true;
  } catch (winrt::hresult_error const& error) {
    REXLOG_ERROR("UWP CoreWindow initialization failed: {:#x}", uint32_t(error.code().value));
    RevokeEvents();
    return false;
  }
}

void WindowUWP::RevokeEvents() {
  closed_revoker_.revoke();
  size_revoker_.revoke();
  activated_revoker_.revoke();
  visibility_revoker_.revoke();
  key_down_revoker_.revoke();
  key_up_revoker_.revoke();
  dpi_revoker_.revoke();
}

void WindowUWP::RequestCloseImpl() {
  if (phase() != Phase::kOpen) {
    return;
  }
  WindowDestructionReceiver receiver(this);
  if (!SendCloseRequestToListeners(receiver) || receiver.IsWindowDestroyed()) {
    return;
  }
  OnBeforeClose(receiver);
  if (receiver.IsWindowDestroyed()) {
    return;
  }
  RevokeEvents();
  OnAfterClose();
  WindowUWP* self = this;
  g_main_loop_window.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
}

void WindowUWP::UpdateSize() {
  auto bounds = window_.Bounds();
  double scale = display_.RawPixelsPerViewPixel();
  WindowDestructionReceiver receiver(this);
  OnActualSizeUpdate(uint32_t(std::lround(bounds.Width * scale)),
                     uint32_t(std::lround(bounds.Height * scale)), receiver);
}

void WindowUWP::ApplyNewFullscreen() {
  // Xbox Dev Mode owns the fullscreen view and the desktop UWP host composes
  // the CoreWindow directly. Requesting a second fullscreen transition while
  // the splash is being dismissed can leave ApplicationFrameHost displaying
  // the package splash even after the first swap-chain Present succeeds.
  // Keep the logical state in sync, but let the host choose the mode.
  OnDesiredFullscreenUpdate(true);
}

void WindowUWP::ApplyNewDesiredLogicalSize() {
  auto view = winrt::Windows::UI::ViewManagement::ApplicationView::GetForCurrentView();
  view.TryResizeView({float(GetDesiredLogicalWidth()), float(GetDesiredLogicalHeight())});
}

void WindowUWP::ApplyNewTitle() {
  winrt::Windows::UI::ViewManagement::ApplicationView::GetForCurrentView().Title(
      winrt::to_hstring(GetTitle()));
}

void WindowUWP::ApplyNewCursorVisibility(CursorVisibility) {
  // Controller-only Xbox UX: no physical or ImGui mouse cursor is exposed.
  window_.PointerCursor(nullptr);
}

void WindowUWP::FocusImpl() { window_.Activate(); }

std::unique_ptr<Surface> WindowUWP::CreateSurfaceImpl(Surface::TypeFlags allowed_types) {
  if (allowed_types & Surface::kTypeFlag_WinRTCoreWindow) {
    return std::make_unique<CoreWindowSurface>(window_);
  }
  REXLOG_ERROR("Graphics provider does not support a UWP CoreWindow surface");
  return nullptr;
}

bool WindowUWP::HasPendingPaintForMainLoop() const {
  return paint_pending_->load(std::memory_order_acquire) && phase() == Phase::kOpen;
}

bool WindowUWP::RunPendingPaintFromMainLoop() {
  if (!paint_pending_->exchange(false, std::memory_order_acq_rel)) {
    return false;
  }
  if (!alive_->load() || phase() != Phase::kOpen) {
    return false;
  }
  static std::atomic_uint32_t paint_count = 0;
  const auto index = paint_count.fetch_add(1, std::memory_order_relaxed) + 1;
  if (index <= 3) {
    REXLOG_INFO("UWP main loop v39: paint {}", index);
  }
  OnPaint();
  return true;
}

void WindowUWP::RequestPaintImpl() {
  if (paint_pending_->exchange(true)) {
    return;
  }
  if (g_main_loop_window.load(std::memory_order_acquire) == this) {
    // RunMainMessageLoop paints while paint_pending_ is set and does not block
    // meanwhile. From another thread, only wake its ProcessOneAndAllPending.
    bool ui_thread = false;
    try {
      ui_thread = dispatcher_.HasThreadAccess();
    } catch (winrt::hresult_error const&) {
    }
    if (!ui_thread) {
      try {
        dispatcher_.RunAsync(winrt::Windows::UI::Core::CoreDispatcherPriority::Normal, [] {});
      } catch (winrt::hresult_error const&) {
      }
    }
    return;
  }
  auto alive = alive_;
  auto pending = paint_pending_;
  try {
    // CoreDispatcher can indefinitely defer Low work once its initial batch
    // has completed. That left an active launcher on the shell splash after
    // its first ImGui frame: the drawer correctly requested its next frame,
    // but that frame was never dispatched. Normal work is still paced by the
    // D3D presenter and input events retain their dispatcher priority.
    dispatcher_.RunAsync(winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
        [this, alive, pending] {
          pending->store(false);
          if (alive->load() && phase() == Phase::kOpen) {
            static std::atomic_uint32_t paint_count = 0;
            const auto index = paint_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (index <= 3) {
              REXLOG_INFO("UWP CoreWindow dispatching paint {}", index);
            }
            OnPaint();
          }
        });
  } catch (winrt::hresult_error const&) {
    pending->store(false);
  }
}

void WindowUWP::HandleKey(winrt::Windows::UI::Core::KeyEventArgs const& args, bool down) {
  using winrt::Windows::System::VirtualKey;
  using winrt::Windows::UI::Core::CoreVirtualKeyStates;
  auto pressed = [this](VirtualKey key) {
    return (window_.GetKeyState(key) & CoreVirtualKeyStates::Down) != CoreVirtualKeyStates::None;
  };
  static std::atomic<bool> logged_first_key = false;
  if (down && !logged_first_key.exchange(true)) {
    REXLOG_INFO("UWP CoreWindow first key: virtual_key={}", int(args.VirtualKey()));
  }
  auto status = args.KeyStatus();
  KeyEvent event(this, static_cast<rex::ui::VirtualKey>(args.VirtualKey()), status.RepeatCount,
                 status.WasKeyDown, pressed(VirtualKey::Shift), pressed(VirtualKey::Control),
                 pressed(VirtualKey::Menu), pressed(VirtualKey::LeftWindows) ||
                                            pressed(VirtualKey::RightWindows));
  WindowDestructionReceiver receiver(this);
  if (down) {
    OnKeyDown(event, receiver);
  } else {
    OnKeyUp(event, receiver);
  }
  // Gamepad keys reach the game and the overlay through XInput. Left
  // unhandled, B turns into a system back request (Dev Home on Xbox).
  const VirtualKey virtual_key = args.VirtualKey();
  const bool gamepad_key = virtual_key >= VirtualKey::GamepadA &&
                           virtual_key <= VirtualKey::GamepadRightThumbstickLeft;
  args.Handled(event.is_handled() || gamepad_key);
}

}  // namespace rex::ui
